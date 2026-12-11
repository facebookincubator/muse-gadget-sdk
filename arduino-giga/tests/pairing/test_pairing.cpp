/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Native tests for GigaPairing's portable pieces, with the SDK's real Link
// setup core (portable/mg_link_setup, unmodified): the BLE event queue that
// keeps ArduinoBLE's handlers from re-entering the core, the MTU bound, the
// notification cut rule, and a get_device_info exchange driven exactly as
// giga_pairing_poll() drives it, including a write that arrives from inside
// a notification (ArduinoBLE polls HCI there while the controller is busy).
#include "GigaPairing.h"
#include "GigaBlePolicy.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <api/RingBuffer.h>   // the Arduino Mbed core's own RingBufferN
// The test links the GIGA's Link setup fork (src/shared/sdk_link_setup.c):
// its header must be the one every mgls_* user here sees (one struct layout).
#if defined(GIGA_TEST_EXPECT_LINK_FORK)
static_assert(MGLS_GIGA_TARGET_EXTENSION == 1, "pairing test must see third_party/giga_link_setup's mg_link_setup.h");
#endif

namespace {
using Q=mg_giga::BleEventQueue;

void test_queue() {
    Q q;uint8_t out[Q::kMax];size_t n=0;Q::Kind k;
    const uint8_t a[]={1,2,3},b[]={4};
    assert(q.push(Q::Connect,nullptr,0) && q.push(Q::SetupRx,a,3) && q.push(Q::ControlRx,b,1));
    assert(q.pop(k,out,sizeof out,n) && k==Q::Connect && n==0);
    assert(q.pop(k,out,sizeof out,n) && k==Q::SetupRx && n==3 && !memcmp(out,a,3));
    assert(q.pop(k,out,sizeof out,n) && k==Q::ControlRx && n==1 && out[0]==4);
    assert(!q.pop(k,out,sizeof out,n) && !q.take_overflow());
    // Writes may take all but two slots; link events always fit.
    for(size_t i=0;i<Q::kSlots-Q::kLinkReserve;i++)assert(q.push(Q::SetupRx,a,3));
    assert(!q.push(Q::SetupRx,a,3) && q.take_overflow());
    assert(q.push(Q::Disconnect,nullptr,0) && q.push(Q::Connect,nullptr,0));
    assert(!q.push(Q::Disconnect,nullptr,0) && q.take_overflow());
    std::vector<int> order;
    while(q.pop(k,out,sizeof out,n))order.push_back(k);
    assert(order.size()==Q::kSlots && order[Q::kSlots-2]==Q::Disconnect && order[Q::kSlots-1]==Q::Connect);
    uint8_t big[Q::kMax+1]={};
    assert(!q.push(Q::SetupRx,big,sizeof big) && q.take_overflow());
    assert(!q.push(Q::None,nullptr,0) && q.take_overflow());
    assert(q.push(Q::SetupRx,big,Q::kMax) && !q.pop(k,out,10,n) && q.count()==1);  // cap too small: kept
    q.clear();assert(q.count()==0);
    const uint8_t blocked=1;
    assert(q.push(Q::Connect,&blocked,1));
    assert(q.pop(k,out,sizeof out,n) && k==Q::Connect && n==1 && out[0]==1);
    assert(q.push(Q::Disconnect,nullptr,0));
    assert(q.pop(k,out,sizeof out,n) && k==Q::Disconnect && n==0);
    puts("PASS queue: order, link reserve, explicit overflow, bounds, blocked-connect marker");
}

void test_advertising_contract() {
    assert((mgls_adv_flags(false)&MGLS_ADV_FLAG_GADGET)!=0);
    assert((mgls_adv_flags(true)&MGLS_ADV_FLAG_GADGET)!=0);
    // The Wi-Fi-only profile (MG_GIGA_BLE_GADGET=0): no BLE-gadget bit.
    assert(mg_giga::community_setup_flags(mgls_adv_flags(false),MGLS_ADV_FLAG_GADGET,false)==0);
    assert(mg_giga::community_setup_flags(mgls_adv_flags(true),MGLS_ADV_FLAG_GADGET,false)==MGLS_ADV_FLAG_SET_UP);
    // The live-call build: a Muse Gadget over Bluetooth (0x02 / 0x03, Gadget setup v2).
    assert(mg_giga::community_setup_flags(mgls_adv_flags(false),MGLS_ADV_FLAG_GADGET)==MGLS_ADV_FLAG_GADGET);
    assert(mg_giga::community_setup_flags(mgls_adv_flags(true),MGLS_ADV_FLAG_GADGET)==(MGLS_ADV_FLAG_GADGET|MGLS_ADV_FLAG_SET_UP));
    puts("PASS advertising flags: Wi-Fi-only clears the gadget bit; the live-call gadget keeps it; setup-complete preserved");
}

void test_mtu_and_cut() {
    assert(mg_giga::safe_att_mtu(0)==23 && mg_giga::safe_att_mtu(27)==23);
    assert(mg_giga::safe_att_mtu(251)==242 && mg_giga::safe_att_mtu(1024)==247);
    assert(mg_giga::safe_att_mtu(64)==55);
    assert(mg_giga::notify_cut_acceptable(160,160) && !mg_giga::notify_cut_acceptable(160,20));
    assert(mg_giga::notify_cut_acceptable(27,20) && !mg_giga::notify_cut_acceptable(28,20));
    puts("PASS mtu bound (controller ACL buffer) and notification cut rule");
}

// ---- The real core, driven like giga_pairing_poll() ---------------------------------------
struct Rig {
    mgls_t s{};mgls_config_t cfg{};Q q;
    int depth=0;            // core calls in progress
    int maxDepth=0;
    uint16_t mtu=247;
    std::vector<std::vector<uint8_t>> notes;
    std::vector<uint8_t> nestedWrite;
    mg_giga::SetupTrace trace;  // delivered by the next notification (as HCI polling would)
    int deferred=0,borrows=0,releases=0;
    uint8_t addr[6]={0xa1,0xb2,0xc3,0x0a,0x0b,0x0c};
};
Rig *rig=nullptr;

struct Call { Call() {if(++rig->depth>rig->maxDepth)rig->maxDepth=rig->depth;} ~Call() {--rig->depth;} };
void handlerWrite(const std::vector<uint8_t> &w) {  // what onSetupWrite does
    if(rig->depth>0)++rig->deferred;
    rig->trace.rx_write(w.data(),w.size());
    assert(rig->q.push(Q::SetupRx,w.data(),w.size()));
}
int notify(void *,const uint8_t *d,size_t n) {
    assert(rig->depth==1);  // called from inside the core only
    size_t cap=rig->mtu-3u;
    if(n>cap && n>27)return -1;
    rig->notes.emplace_back(d,d+n);
    rig->trace.tx_notify(d,n);
    if(!rig->nestedWrite.empty()) {std::vector<uint8_t> w;w.swap(rig->nestedWrite);handlerWrite(w);}
    return MGLS_OK;
}
void *borrow(void *,size_t n) {++rig->borrows;return calloc(1,n);}
void release(void *,void *p) {++rig->releases;free(p);}
void disconnect(void *) {}
int rnd(void *,uint8_t *o,size_t n) {for(size_t i=0;i<n;i++)o[i]=(uint8_t)(i*37+11);return 0;}
int commit(void *,const mgls_credentials_t *) {return -1;}
const char *sdk(void *,size_t *n) {*n=0;return nullptr;}
void ev(void *,enum mgls_event) {}
bool setUp(void *) {return false;}
bool mayPrompt(void *,uint32_t since) {return since>=MGLS_RESETUP_PROMPT_MS;}

void drain(uint32_t now) {
    Q::Kind k;uint8_t buf[Q::kMax];size_t n;
    while(rig->q.pop(k,buf,sizeof buf,n)) {
        Call c;
        if(k==Q::Connect)mgls_connected(&rig->s,now);
        else if(k==Q::Disconnect)mgls_disconnected(&rig->s);
        else if(k==Q::SetupRx) {mgls_rx(&rig->s,buf,n);mgls_poll(&rig->s,now);}
    }
}
void poll(uint32_t now) {
    drain(now);
    {Call c;mgls_mtu_changed(&rig->s,rig->mtu);mgls_poll(&rig->s,now);}
    drain(now);
}
std::vector<uint8_t> chunk(const std::string &json) {
    std::vector<uint8_t> w={0xFE,0,1};w.insert(w.end(),json.begin(),json.end());return w;
}
std::string reassemble() {
    std::string out;
    for(auto &n:rig->notes) {assert(n.size()>=3 && n[0]==0xFE);out.append(n.begin()+3,n.end());}
    return out;
}

void setup_rig(Rig &r) {
    rig=&r;
    r.cfg.bd_addr=r.addr;r.cfg.firmware_version="0.1.0";r.cfg.mgcommands=1;
    r.cfg.borrow=borrow;r.cfg.release=release;r.cfg.notify=notify;r.cfg.disconnect=disconnect;
    r.cfg.random=rnd;r.cfg.commit=commit;r.cfg.sdk_token=sdk;r.cfg.event=ev;
    r.cfg.set_up=setUp;r.cfg.may_prompt=mayPrompt;
    assert(mgls_init(&r.s,&r.cfg)==MGLS_OK);
}

void test_device_info(uint16_t mtu,bool gadget=true) {
    Rig r;setup_rig(r);r.mtu=mtu;r.cfg.mgcommands=gadget?1:0;
    r.q.push(Q::Connect,nullptr,0);poll(1000);
    handlerWrite(chunk("{\"action\":\"get_device_info\"}"));
    for(uint32_t t=1010;t<1200 && r.notes.empty();t+=10)poll(t);
    for(uint32_t t=1200;t<1400;t+=10)poll(t);
    std::string info=reassemble();
    assert(info.find("\"type\":\"device_info\"")!=std::string::npos);
    assert(info.find("\"node_id\":\"homelink-0a0b0c\"")!=std::string::npos);
    if(gadget)assert(info.find("\"mgcommands\":1")!=std::string::npos);
    else assert(info.find("\"mgcommands\"")==std::string::npos);
    for(auto &n:r.notes)assert(n.size()<=(size_t)mtu-3 && n.size()<=160);
    assert(r.borrows==1 && r.releases==1);  // workspace lent and given back after the plaintext exchange
    assert(r.maxDepth==1 && r.depth==0);
    printf("PASS get_device_info gadget=%d through the queue at MTU %u (%zu notifications)\n",gadget?1:0,mtu,r.notes.size());
}

void test_write_during_notification_is_deferred() {
    Rig r;setup_rig(r);r.mtu=23;  // many small notifications
    r.q.push(Q::Connect,nullptr,0);poll(1000);
    handlerWrite(chunk("{\"action\":\"get_device_info\"}"));
    r.nestedWrite=chunk("{\"action\":\"get_device_info\"}");  // arrives inside the first notification
    for(uint32_t t=1010;t<3000;t+=10)poll(t);
    assert(r.deferred==1 && r.maxDepth==1);  // never re-entered
    std::string all=reassemble();
    size_t first=all.find("\"type\":\"device_info\""),second=all.find("\"type\":\"device_info\"",first+1);
    assert(first!=std::string::npos && second!=std::string::npos);  // both answered, in order
    printf("PASS a write arriving inside a notification is queued, not re-entered (%d deferred)\n",r.deferred);
}

void test_back_to_back_messages_both_answered() {
    // Two whole messages delivered by one BLE poll (write without response
    // during a long display frame): each is handled before the next.
    Rig r;setup_rig(r);r.mtu=185;
    r.q.push(Q::Connect,nullptr,0);poll(1000);
    std::string raw="{\"action\":\"get_device_info\"}";
    handlerWrite(std::vector<uint8_t>(raw.begin(),raw.end()));   // unframed, 28 bytes
    handlerWrite(chunk("{\"action\":\"get_device_info\"}"));
    poll(1010);for(uint32_t t=1020;t<1500;t+=10)poll(t);
    std::string all=reassemble();
    size_t a=all.find("\"type\":\"device_info\""),b=all.find("\"type\":\"device_info\"",a+1);
    assert(a!=std::string::npos && b!=std::string::npos);
    puts("PASS two messages in one BLE poll are both handled (no busy drop)");
}

void test_trace_classification() {
    Rig r;setup_rig(r);r.mtu=185;
    r.q.push(Q::Connect,nullptr,0);poll(1000);
    std::string raw="{\"action\":\"get_device_info\"}";
    handlerWrite(std::vector<uint8_t>(raw.begin(),raw.end()));
    for(uint32_t t=1010;t<1300;t+=10)poll(t);
    assert(r.trace.size()==2);
    const mg_giga::SetupTraceEntry &rx=r.trace.at(0),&tx=r.trace.at(1);
    assert(rx.dir=='R' && rx.bytes==28 && rx.writes==1 && rx.framed==0 && rx.parse==0);
    assert(!strcmp(rx.kind,"get_device_info") && !strcmp(rx.fields,"action"));
    assert(tx.dir=='T' && tx.bytes==301 && tx.writes==2 && tx.framed==1 && tx.parse==0 && !strcmp(tx.kind,"device_info"));
    assert(!strcmp(tx.fields,"type,node_id,version,device_id,mac,model,pairing_protocol,pairing_auth,pairing_auth_epoch,"
                             "pairing_policy,build_sha,wifi,mgcommands"));
    // Identity as prefix class and length only: no address bytes.
    assert(strstr(tx.safe,"node_id=homelink/15") && strstr(tx.safe,"device_id=hatch/28") && strstr(tx.safe,"mac=?/17"));
    assert(strstr(tx.safe,"wifi=none") && strstr(tx.safe,"mgcommands=1") && strstr(tx.safe,"pairing_protocol=5,"));
    assert(strstr(tx.safe,"pairing_auth_epoch=0,") && !strstr(tx.safe,"??"));  // numbers end at their own text
    assert(!strstr(tx.safe,"0a") && !strstr(tx.safe,"0b0c") && !strstr(tx.fields,"0b"));

    mg_giga::SetupTrace t;
    // A hello: key material never appears, literals do.
    std::string pub(87,'Q'),nonce(22,'Z');
    std::string hello="{\"action\":\"pairing_client_hello\",\"version\":5,\"pairing_auth\":\"none\",\"pairing_policy\":"
                      "\"confirm_press\",\"mobile_pub\":\""+pub+"\",\"mobile_nonce\":\""+nonce+"\"}";
    std::vector<uint8_t> w=chunk(hello);  // too long for one 182-byte write: split it
    std::vector<uint8_t> c0={0xFE,0,2},c1={0xFE,1,2};
    c0.insert(c0.end(),hello.begin(),hello.begin()+179);c1.insert(c1.end(),hello.begin()+179,hello.end());
    t.rx_write(c0.data(),c0.size());t.rx_write(c1.data(),c1.size());
    assert(t.size()==1);
    const mg_giga::SetupTraceEntry &h=t.at(0);
    assert(h.writes==2 && h.framed==1 && h.parse==0 && h.bytes==hello.size() && !strcmp(h.kind,"pairing_client_hello"));
    assert(!strcmp(h.fields,"action,version,pairing_auth,pairing_policy,mobile_pub,mobile_nonce"));
    assert(strstr(h.safe,"version=5") && strstr(h.safe,"pairing_policy=confirm_press"));
    assert(!strstr(h.safe,"QQQ") && !strstr(h.safe,"ZZZ") && !strstr(h.fields,"QQQ"));
    // A bare status, invalid JSON, a non-JSON write, a lost fragment.
    const char st[]="error_pairing_invalid_hello";t.tx_notify((const uint8_t *)st,sizeof st-1);
    assert(t.at(1).parse==-4 && !strcmp(t.at(1).kind,"error_pairing_invalid_hello"));
    const char bad[]="{\"action\":";t.rx_write((const uint8_t *)bad,sizeof bad-1);
    assert(t.at(2).parse==-1 && t.at(2).kind[0]==0);
    const uint8_t bin[]={0x01,0x02,0x03,0x04};t.rx_write(bin,sizeof bin);
    assert(t.at(3).parse==-2 && !strcmp(t.at(3).kind,"first_byte_0x01"));
    std::vector<uint8_t> skip={0xFE,1,3,'x'};t.rx_write(skip.data(),skip.size());
    assert(t.rx_fragments_lost==1 && t.size()==5 && t.at(4).parse==-5 && !strcmp(t.at(4).safe,"chunks=0/3,reason=out_of_order,got_idx=1"));
    // Long secret-looking values in literal fields are not printed.
    std::string odd="{\"action\":\"x\",\"version\":\""+std::string(40,'S')+"\"}";
    t.rx_write((const uint8_t *)odd.data(),odd.size());
    assert(t.at(5).parse==0 && !strstr(t.at(5).safe,"SSS") && !strcmp(t.at(5).fields,"action,version"));
    puts("PASS trace: framing, parse, kinds, field names, literal values only, identity class/len");
}

// The receive ring, with the core's real RingBufferN (cores/arduino/api/
// RingBuffer.h) and the size the isolated ArduinoBLE's patched header uses
// (GIGA_BLE_HEADER_RING, read from it by run_native.sh). handleRxData() below
// is ArduinoBLE's drop rule verbatim: a chunk that does not fit is dropped.
template <int N> struct Transport {
    arduino::RingBufferN<N> rx;uint32_t dropped=0;
    void handleRxData(const uint8_t *data,uint8_t len) {
        if(rx.availableForStore()<len) {dropped+=len;return;}   // "drop!"
        for(int i=0;i<len;i++)rx.store_char(data[i]);
    }
};
std::vector<uint8_t> hciWrite(uint8_t idx,uint8_t total,size_t value) {   // H4 ACL packet carrying an ATT write command
    size_t att=3+value;std::vector<uint8_t> p={0x02,0x40,0x00,(uint8_t)((att+4)&255),(uint8_t)((att+4)>>8),
                                               (uint8_t)(att&255),(uint8_t)(att>>8),0x04,0x00,0x52,0x2a,0x00};
    p.push_back(0xFE);p.push_back(idx);p.push_back(total);
    for(size_t i=3;i<value;i++)p.push_back((uint8_t)(i*7));
    return p;
}
void test_receive_ring_capacity() {
    static_assert(GIGA_BLE_HEADER_RING==16384,"the isolated header must carry the 16384 setting");
    // RingBufferN<N> counts elements: it holds exactly N bytes (no empty slot).
    {Transport<256> t;assert(t.rx.availableForStore()==256);for(int i=0;i<256;i++)t.rx.store_char(1);
     assert(t.rx.isFull() && t.rx.availableForStore()==0 && t.rx.available()==256);}
    std::vector<uint8_t> a=hciWrite(0,2,182),b=hciWrite(1,2,67),nocp={0x04,0x13,0x05,0x01,0x40,0x00,0x01,0x00};
    assert(a.size()==194 && b.size()==79);
    // Upstream size: the second write of the burst is dropped.
    {Transport<256> t;t.handleRxData(a.data(),(uint8_t)a.size());t.handleRxData(b.data(),(uint8_t)b.size());
     assert(t.dropped==79 && t.rx.available()==194);}
    // The isolated build's size: a whole provision-sized burst (3.5 KB of
    // full-MTU writes plus completed-packet events) fits before one poll.
    {Transport<GIGA_BLE_HEADER_RING> t;size_t sent=0;
     for(int i=0;i<18;i++) {t.handleRxData(a.data(),(uint8_t)a.size());t.handleRxData(nocp.data(),(uint8_t)nocp.size());sent+=a.size()+nocp.size();}
     assert(t.dropped==0 && (size_t)t.rx.available()==sent);
     std::vector<uint8_t> out;while(t.rx.available())out.push_back((uint8_t)t.rx.read_char());
     for(size_t i=0;i<out.size();i+=a.size()+nocp.size())assert(!memcmp(out.data()+i,a.data(),a.size()));}
    // A call's video burst: 150 ms at ~110 KB/s of full-MTU writes fits.
    {Transport<GIGA_BLE_HEADER_RING> t;size_t sent=0;
     while(sent+a.size()<=16000) {t.handleRxData(a.data(),(uint8_t)a.size());sent+=a.size();}
     assert(t.dropped==0 && (size_t)t.rx.available()==sent);}
    puts("PASS receive ring: RingBufferN<N> holds N; 256 drops the 2nd write, the isolated 16384 keeps a 3.6 KB setup burst and 16 KB of video");
}

void test_activity_clock_consistency() {
    using namespace mg_giga;
    LinkState l;l.connected=true;
    // A notification completed 2 ms after the main loop sampled its clock.
    // The old unsigned subtraction made a live link look 49 days idle.
    l.idle_ms=static_cast<uint32_t>(1000u-1002u);
    assert(link_droppable(l,kStaleLinkMs));
    l.idle_ms=activity_age(1000u,1002u);
    assert(l.idle_ms==0 && !link_droppable(l,kStaleLinkMs));
    assert(!link_droppable(l,kDiscoveryClearIdleMs));
    assert(activity_age(1008u,1002u)==6u);
    assert(activity_age(0x10u,0xfffffff0u)==32u);
    assert(activity_age(0xfffffff0u,0x10u)==0u);
    l.idle_ms=activity_age(31002u,1002u);
    assert(link_droppable(l,kStaleLinkMs));
    puts("PASS activity clock: future samples never disconnect live links; wrap and real idle deadlines work");
}

void test_stale_link_policy() {
    mg_giga::LinkState l;l.connected=true;l.idle_ms=mg_giga::kStaleLinkMs;
    assert(mg_giga::link_droppable(l,mg_giga::kStaleLinkMs));
    l.idle_ms=mg_giga::kStaleLinkMs-1;assert(!mg_giga::link_droppable(l,mg_giga::kStaleLinkMs));
    l.idle_ms=mg_giga::kStaleLinkMs;
    l.session=true;assert(!mg_giga::link_droppable(l,mg_giga::kStaleLinkMs));l.session=false;
    l.armed=true;assert(!mg_giga::link_droppable(l,mg_giga::kStaleLinkMs));l.armed=false;
    l.provisioned=true;assert(!mg_giga::link_droppable(l,mg_giga::kStaleLinkMs));l.provisioned=false;
    l.connected=false;assert(!mg_giga::link_droppable(l,mg_giga::kStaleLinkMs));l.connected=true;
    l.idle_ms=mg_giga::kDiscoveryClearIdleMs;assert(mg_giga::link_droppable(l,mg_giga::kDiscoveryClearIdleMs));
    l.idle_ms=mg_giga::kDiscoveryClearIdleMs-1;assert(!mg_giga::link_droppable(l,mg_giga::kDiscoveryClearIdleMs));
    puts("PASS stale link policy: only a quiet, unset-up link without session or prompt");
}

void test_partial_messages_are_traced() {
    mg_giga::SetupTrace t;
    std::string hello="{\"action\":\"pairing_client_hello\",\"version\":5,\"mobile_pub\":\""+std::string(200,'Q')+"\"}";
    std::vector<uint8_t> c0={0xFE,0,2};c0.insert(c0.end(),hello.begin(),hello.begin()+179);
    t.rx_write(c0.data(),c0.size(),1000);
    uint8_t next,total;uint16_t bytes;uint32_t age;
    t.rx_pending(next,total,bytes,1500,age);
    assert(next==1 && total==2 && bytes==179 && age==500 && t.size()==0);
    t.expire(1000+mg_giga::kStaleLinkMs-1,mg_giga::kStaleLinkMs);assert(t.size()==0);
    t.expire(1000+mg_giga::kStaleLinkMs,mg_giga::kStaleLinkMs);
    assert(t.size()==1 && t.at(0).parse==-5 && t.at(0).dir=='R' && t.at(0).bytes==179 && t.at(0).writes==1);
    assert(!strcmp(t.at(0).kind,"pairing_client_hello") && !strcmp(t.at(0).safe,"chunks=1/2,reason=timeout"));
    assert(!strstr(t.at(0).safe,"QQ") && !strstr(t.at(0).kind,"QQ"));
    t.rx_pending(next,total,bytes,99999,age);assert(!next && !total && !bytes);
    // Abandoned by the link closing, by a restart, out of order, by a cut-off action word.
    t.rx_write(c0.data(),c0.size(),2000);t.link_reset();
    assert(t.size()==2 && !strcmp(t.at(1).safe,"chunks=1/2,reason=link_closed"));
    t.rx_write(c0.data(),c0.size(),3000);t.rx_write(c0.data(),c0.size(),3001);
    assert(t.size()==3 && !strcmp(t.at(2).safe,"chunks=1/2,reason=restarted"));
    std::vector<uint8_t> c2={0xFE,2,2,'x'};t.rx_write(c2.data(),c2.size(),3002);
    assert(t.size()==4 && !strcmp(t.at(3).safe,"chunks=1/2,reason=out_of_order,got_idx=2"));
    std::vector<uint8_t> cut={0xFE,0,3};const char pre[]="{\"action\":\"pairing_cli";cut.insert(cut.end(),pre,pre+sizeof pre-1);
    t.rx_write(cut.data(),cut.size(),4000);t.link_reset();
    assert(!strcmp(t.at(4).kind,"pairing_cli~") && !strcmp(t.at(4).safe,"chunks=1/3,reason=link_closed"));
    std::vector<uint8_t> opaque={0xFE,0,2,0x8a,0x01,0x02};t.rx_write(opaque.data(),opaque.size(),5000);t.link_reset();
    assert(!strcmp(t.at(5).kind,"(unknown)"));
    puts("PASS partial messages: chunks seen/total, reason, action word only");
}
}

int main() {
    test_queue();
    test_advertising_contract();
    test_mtu_and_cut();
    test_device_info(247);
    test_device_info(185);
    test_device_info(23);
    test_device_info(247,false);
    test_device_info(185,false);
    test_device_info(23,false);
    test_write_during_notification_is_deferred();
    test_back_to_back_messages_both_answered();
    test_trace_classification();
    test_receive_ring_capacity();
    test_activity_clock_consistency();
    test_stale_link_policy();
    test_partial_messages_are_traced();
    puts("PASS all pairing tests");
}
