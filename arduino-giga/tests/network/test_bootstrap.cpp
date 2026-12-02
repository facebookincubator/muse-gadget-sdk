/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "network/giga_ntp.h"
#include "network/giga_wifi_settings.h"
#include "network/giga_wifi_commit_barrier.h"
#include "GigaBlePolicy.h"
#include <stdio.h>
#include <string.h>
static unsigned checks=0,failed=0;
#define CHECK(x) do{++checks;if(!(x)){++failed;fprintf(stderr,"failed line %d: %s\n",__LINE__,#x);}}while(0)
static void put32(uint8_t *p,uint32_t n){p[0]=n>>24;p[1]=n>>16;p[2]=n>>8;p[3]=n;}
int main(){
    using namespace giga::clock;
    uint8_t tag[8]={0x12,0x34,0x56,0x78,0xab,0xcd,0xef,0x01},packet[256],req[48];
    request(req,tag);CHECK(req[0]==0x23);CHECK(!memcmp(req+40,tag,8));
    for(unsigned i=1;i<40;++i)CHECK(req[i]==0);
    auto good=[&](){memset(packet,0,sizeof(packet));packet[0]=0x24;packet[1]=2;memcpy(packet+24,tag,8);
        put32(packet+32,static_cast<uint32_t>(kNtpEpoch+1796064000ull));put32(packet+40,static_cast<uint32_t>(kNtpEpoch+1796064001ull));};
    uint64_t epoch=123;good();CHECK(parse(packet,48,tag,epoch)==Reply::Ok && epoch==1796064001ull);
    for(size_t n=0;n<48;++n){epoch=123;CHECK(parse(packet,n,tag,epoch)==Reply::Short && epoch==0);}
    CHECK(parse(nullptr,48,tag,epoch)==Reply::Short);
    good();packet[0]|=0xc0;CHECK(parse(packet,48,tag,epoch)==Reply::Unsynchronised);
    good();packet[0]=0x23;CHECK(parse(packet,48,tag,epoch)==Reply::Mode);
    good();packet[0]=0x34;CHECK(parse(packet,48,tag,epoch)==Reply::Mode);
    good();packet[1]=0;CHECK(parse(packet,48,tag,epoch)==Reply::Stratum);
    good();packet[1]=16;CHECK(parse(packet,48,tag,epoch)==Reply::Stratum);
    for(unsigned i=0;i<8;++i){good();packet[24+i]^=1;CHECK(parse(packet,48,tag,epoch)==Reply::Origin);}
    good();put32(packet+40,0);CHECK(parse(packet,48,tag,epoch)==Reply::Timestamp);
    good();put32(packet+32,0);CHECK(parse(packet,48,tag,epoch)==Reply::Timestamp);
    good();put32(packet+40,static_cast<uint32_t>(kNtpEpoch+1796063999ull));CHECK(parse(packet,48,tag,epoch)==Reply::Timestamp);
    good();put32(packet+40,static_cast<uint32_t>(kNtpEpoch+1796064030ull));CHECK(parse(packet,48,tag,epoch)==Reply::Timestamp);
    good();put32(packet+32,static_cast<uint32_t>(kNtpEpoch+1704067199ull));put32(packet+40,static_cast<uint32_t>(kNtpEpoch+1704067199ull));CHECK(parse(packet,48,tag,epoch)==Reply::Range);
    good();put32(packet+32,static_cast<uint32_t>(kNtpEpoch+2208988800ull));put32(packet+40,static_cast<uint32_t>(kNtpEpoch+2208988801ull));CHECK(parse(packet,48,tag,epoch)==Reply::Ok && epoch==2208988801ull);
    good();packet[0]=0x1c;CHECK(parse(packet,48,tag,epoch)==Reply::Ok); // version 3 server
    using mg_giga::advertising_plan;
    CHECK(mg_giga::kBleGadgetService);   // the live-call build (MG_GIGA_BLE_GADGET=1, the default)
    for(unsigned flags=0;flags<=255;++flags) {
        // The Wi-Fi-only profile clears only the gadget bit; the gadget keeps it.
        uint8_t out=mg_giga::community_setup_flags(static_cast<uint8_t>(flags),2,false);
        CHECK((out&2u)==0);
        CHECK(out==static_cast<uint8_t>(flags&~2u));
        CHECK(mg_giga::community_setup_flags(static_cast<uint8_t>(flags),2,true)==flags);
    }
    // Wi-Fi-only (gadget=false): setup-only, radio-quiet once paired.
    CHECK(advertising_plan(false,false,50000,0,false).enabled && !advertising_plan(false,false,50000,0,false).gadget);
    CHECK(!advertising_plan(true,false,29999,0,false).enabled && !advertising_plan(true,false,29999,0,false).gadget);
    CHECK(!advertising_plan(true,false,30000,0,false).enabled);
    CHECK(advertising_plan(true,true,100000,0,false).enabled && advertising_plan(true,true,100000,0,false).interval==160);
    CHECK(!advertising_plan(true,false,5,0xfffffff0u,false).enabled); // wrap cannot enable a paired accessory
    // The gadget: Link setup until set up; then musegadgets, fast for 30 s
    // after boot or a disconnect (and while a call waits), then 417.5 ms; a
    // Pair window takes turns with Link setup every 1.5 s.
    CHECK(advertising_plan(false,false,50000,0,true).enabled && !advertising_plan(false,false,50000,0,true).gadget);
    CHECK(advertising_plan(false,false,50000,0,true).interval==mg_giga::kAdvSetup);
    CHECK(advertising_plan(true,false,29999,0,true).gadget && advertising_plan(true,false,29999,0,true).interval==mg_giga::kAdvFast);
    CHECK(advertising_plan(true,false,30000,0,true).gadget && advertising_plan(true,false,30000,0,true).interval==mg_giga::kAdvSlow);
    CHECK(advertising_plan(true,false,90000,0,true,true).interval==mg_giga::kAdvFast);   // a call waits for a phone
    CHECK(advertising_plan(true,false,5,0xfffffff0u,true).interval==mg_giga::kAdvFast);  // wrap-safe 30 s
    {
        unsigned setup=0,gadget=0;
        for(uint32_t t=0;t<6000;t+=250) {auto p=advertising_plan(true,true,t,0,true);CHECK(p.enabled);(p.gadget?gadget:setup)++;}
        CHECK(setup==12 && gadget==12);
        CHECK(!advertising_plan(true,true,1500,0,true).gadget && advertising_plan(true,true,1499,0,true).gadget);
    }
    for(unsigned mask=0;mask<32;++mask) {
        bool paired=mask&1,discovery=mask&2,active=mask&4,prompt=mask&8,idle=mask&16;
        CHECK(mg_giga::setup_link_quiescent(paired,discovery,active,prompt,idle,false)==
              (paired && !discovery && !active && !prompt && idle));
        CHECK(mg_giga::setup_connection_allowed(paired,discovery,false)==(!paired || discovery));
        // A gadget's link belongs to its musegadgets client: allowed, never closed.
        CHECK(mg_giga::setup_connection_allowed(paired,discovery,true));
        CHECK(!mg_giga::setup_link_quiescent(paired,discovery,active,prompt,idle,true));
    }
    mg_giga::SetupCloseTimer close;
    CHECK(!close.due(true,1000));CHECK(!close.due(true,2499));CHECK(close.due(true,2500));
    CHECK(!close.due(false,2600));CHECK(!close.due(true,5000));CHECK(close.due(true,6500));
    close.cancel();CHECK(!close.due(true,7000));CHECK(!close.due(true,8499));CHECK(close.due(true,8500));
    close.cancel();CHECK(!close.due(true,0xffffff00u));
    CHECK(!close.due(true,static_cast<uint32_t>(0xffffff00u+1499u)));
    CHECK(close.due(true,static_cast<uint32_t>(0xffffff00u+1500u)));
    // A pending auth_ok, confirmation or secure session resets the close delay.
    for(unsigned mask=0;mask<32;++mask) {
        bool q=mg_giga::setup_link_quiescent(mask&1,mask&2,mask&4,mask&8,mask&16,false);
        mg_giga::SetupCloseTimer timer;CHECK(!timer.due(q,0));CHECK(timer.due(q,1500)==q);
    }
    CHECK(giga::wifi::valid("test",4,nullptr,0));
    CHECK(giga::wifi::valid("test",4,"12345678",8));
    CHECK(!giga::wifi::valid(nullptr,0,nullptr,0));
    CHECK(!giga::wifi::valid("test",4,"short",5));
    CHECK(!giga::wifi::valid("bad\n",4,nullptr,0));
    CHECK(!giga::wifi::valid("test",4,"1234567\n",8));
    CHECK(!giga::wifi::valid("test",4,nullptr,8));
    CHECK(giga::wifi::valid("caf\xc3\xa9",5,nullptr,0));
    CHECK(!giga::wifi::valid("\xc0\xaf",2,nullptr,0));
    CHECK(!giga::wifi::valid("\xed\xa0\x80",3,nullptr,0));
    CHECK(!giga::wifi::valid("\xf4\x90\x80\x80",4,nullptr,0));
    CHECK(!giga::wifi::valid("\xc3",1,nullptr,0));
    giga::wifi::CommitBarrier commit;
    CHECK(!commit.waiting(7));commit.joined(7);
    CHECK(commit.waiting(7)); // radio success is not permission to reuse old saved Wi-Fi
    CHECK(commit.waiting(7)); // core's join-success poll still precedes atomic commit
    CHECK(!commit.waiting(8)); // successful durable commit publishes a new generation
    commit.completed();CHECK(!commit.waiting(7));
    commit.joined(9);CHECK(commit.waiting(9));
    commit.completed();CHECK(!commit.waiting(9)); // failed store also releases the barrier
    commit.joined(10);commit.completed();CHECK(!commit.waiting(10)); // cancelled session
    printf("network bootstrap/policy: %u checks, %u failures\n",checks,failed);return failed?1:0;
}
