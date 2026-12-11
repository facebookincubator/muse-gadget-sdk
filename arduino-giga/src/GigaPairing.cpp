/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaPairing.h"
#include "GigaVersion.h"
#include "GigaBlePolicy.h"
#include "GigaNetwork.h"
#include "GigaCapture.h"
#include "voice/giga_voice.h"
#include "network/giga_wifi_settings.h"
static_assert(MGLS_GIGA_TARGET_EXTENSION==1,"GIGA must use its target-local Wi-Fi setup core");
#include "GigaSerialLog.h"
#include "GigaConfig.h"
#include "GigaMemory.h"
#include "GigaCrypto.h"
#include "GigaAvatar.h"
#include "GigaGadget.h"
#include <ArduinoBLE.h>
#include <utility/ATT.h>
#include <utility/HCI.h>
#include <utility/HCICordioTransport.h>
// The isolated ArduinoBLE (tools/setup_ble.py) makes the HCI receive ring a
// build setting; this target needs it large (tools/build.sh sets 16384: a
// call's video bursts, between two polls of a busy main loop).
#if !defined(MG_GIGA_BLE_RX_RING) || MG_GIGA_BLE_RX_RING < 16384
#error "Build with the isolated ArduinoBLE (tools/setup_ble.py) and MG_GIGA_BLE_RX_RING=16384 (tools/build.sh)"
#endif
#include <mg_link_setup.h>
#include <mg_token_proof.h>
#include <mgcommands.h>
#include <stdio.h>
#include <string.h>
static BLEService setupService(MGLS_SERVICE_UUID);
static BLECharacteristic setupRx(MGLS_RX_UUID,BLEWrite|BLEWriteWithoutResponse,512);
static BLECharacteristic setupTx(MGLS_TX_UUID,BLERead|BLENotify,512);
// musegadgets, Battery and the Nordic UART are GigaGadget.cpp's (MG_GIGA_BLE_GADGET).
static BLEService informationService("180A");
static BLEStringCharacteristic manufacturer("2A29",BLERead,16),model("2A24",BLERead,32),revision("2A26",BLERead,16);
static mgls_t setupState={};static mgls_config_t setupConfig={};
static BLEDevice peer;
static uint8_t address[6]={};static char name[30]={},nodeId[33]={},deviceId[33]={};
static GigaConfig *configView=nullptr;
static bool ready=false,advertisingEnabled=false,advertisingGadget=false,rotateNeeded=false;
static bool quietConnection=false,closeRequested=false;
// The musegadgets service is up (MG_GIGA_BLE_GADGET and giga_gadget_begin):
// every profile decision follows it, so a board whose gadget could not start
// stays the consistent Wi-Fi-only community device.
static bool gadgetOn=false;
static mg_giga::SetupCloseTimer closeTimer;
static uint32_t lastAdvertisement=0,discoveryStart=0,fastAdvertisementSince=0;static bool discovery=false;
static uint16_t advertisingInterval=160;
static constexpr uint32_t kDiscoveryMs=60000;static const char *state="Not initialized";
static uint16_t attHandle=0xffff;
static GigaPairingDiag diag;
static mg_giga::BleEventQueue bleEvents;
static mg_giga::SetupTrace trace;
static uint32_t lastSetupActivity=0;  // connect, setup RX write or TX notification

static uint8_t eventBytes[mg_giga::BleEventQueue::kMax];
static int coreDepth=0;  // >0 while an mgls_* call runs (handlers then only queue)
struct CoreCall { CoreCall() {++coreDepth;} ~CoreCall() {--coreDepth;} };
static bool polling=false;  // BLE.poll() is running (giga_pairing_poll or giga_pairing_service)
static bool parseAddress(const String &s,uint8_t out[6],bool reverse) {
    unsigned b[6];if(sscanf(s.c_str(),"%2x:%2x:%2x:%2x:%2x:%2x",b,b+1,b+2,b+3,b+4,b+5)!=6)return false;
    for(int i=0;i<6;i++)out[reverse?5-i:i]=static_cast<uint8_t>(b[i]);
    return true;
}
static uint16_t mtu() {return attHandle!=0xffff?ATT.mtu(attHandle):23;}
static int notifySetup(void *,const uint8_t *bytes,size_t n) {
    if(!peer || !peer.connected() || !setupTx.subscribed() || n>512) {++diag.tx_fail;return -1;}
    // writeValue() notifies the subscribed peer, cutting to MTU - 3 without
    // saying so except through its return value; the value it keeps is the
    // whole message, which is what a later TX read returns (see onLinkUp).
    int sent=setupTx.writeValue(bytes,n);
    if(sent<=0) {++diag.tx_again;return MGLS_AGAIN;}
    if(!mg_giga::notify_cut_acceptable(n,(size_t)sent)) {++diag.tx_truncated;++diag.tx_fail;return -1;}
    trace.tx_notify(bytes,n);lastSetupActivity=millis();
    ++diag.tx_ok;diag.tx_bytes+=n;if(n>diag.tx_max)diag.tx_max=n;
    return MGLS_OK;
}
static void *borrow(void *,size_t n) {
    void *p=giga_alloc(n);
    if(p)++diag.borrows;else ++diag.borrow_failures;
    return p;
}
static void release(void *,void *p) {++diag.releases;giga_free(p);}
static void disconnect(void *) {if(peer)peer.disconnect();}
static int commitPair(void *,const mgls_credentials_t *c) {
    bool ok=giga_config_pair_wifi(c->access_token,c->access_len,c->refresh_token,c->refresh_len,c->k,c->flags,
        c->wifi_supplied?c->ssid:nullptr,c->wifi_supplied?c->ssid_len:0,
        c->wifi_supplied?c->password:nullptr,c->wifi_supplied?c->password_len:0);
    // The core intentionally does not call wifi_cancel after success. Release
    // the two-phase network barrier only after this commit attempt finishes.
    if(c->wifi_supplied)giga_network_wifi_commit_finished();
    return ok?0:-1;
}
static int validateWifi(void *,const char *ssid,size_t sn,const char *password,size_t pn) {
    return giga::wifi::valid(ssid,sn,password,pn)?0:-1;
}
static int joinWifi(void *,bool start,const char *ssid,size_t sn,const char *password,size_t pn) {
    if(start) {giga_capture_cancel();giga_voice_cancel();}
    return giga_network_wifi_join(start,ssid,sn,password,pn);
}
static int scanWifi(void *,bool start,char *out,size_t cap) {return giga_network_wifi_scan(start,out,cap);}
static void cancelWifi(void *) {giga_network_wifi_cancel();}
static int erasePair(void *) {return giga_config_unpair()?0:-1;}
static bool isSetUp(void *) {return giga_config_provisioned();}
static bool mayPrompt(void *,uint32_t age) {return age>=MGLS_RESETUP_PROMPT_MS;}
static const char *sdkToken(void *,size_t *n) {giga_config_copy(*configView);*n=strlen(configView->sdkToken);return *n?configView->sdkToken:nullptr;}
static void forgetPairing() {
    // The owner's Forget over musegadgets (the token proof's clear after a
    // match): the stored set goes and the board advertises Link setup again.
    if(!giga_config_unpair())return;
    muse_avatar_pairing_changed();rotateNeeded=true;giga_gadget_setup_changed();
}
static void event(void *,enum mgls_event value) {
    switch(value) {
    case MGLS_EV_SESSION_STARTED:state="Pairing";++diag.ev_started;diag.last_event="session_started";break;
    case MGLS_EV_CONFIRM_ARMED:state="Tap the confirm circle";++diag.ev_armed;diag.last_event="confirm_armed";break;
    case MGLS_EV_CONFIRMED:state="Provisioning";++diag.ev_confirmed;diag.last_event="confirmed";break;
    case MGLS_EV_NO_SDK_TOKEN:state="SDK token required";++diag.ev_no_sdk_token;diag.last_event="no_sdk_token";break;
    case MGLS_EV_STORAGE_FAILED:state="Credential storage failed";++diag.ev_storage_failed;diag.last_event="storage_failed";break;
    case MGLS_EV_PROVISIONED:
        state="Paired";discovery=false;++diag.ev_provisioned;diag.last_event="provisioned";
        giga_gadget_setup_changed();muse_avatar_pairing_changed();rotateNeeded=true;break;
    case MGLS_EV_UNPAIRED:
        state="Unpaired";++diag.ev_unpaired;diag.last_event="unpaired";
        giga_gadget_setup_changed();muse_avatar_pairing_changed();rotateNeeded=true;break;
    case MGLS_EV_CONFIRM_TIMEOUT:
        ++diag.ev_timeout;diag.last_event="confirm_timeout";
        state=giga_config_provisioned()?"Paired":"Ready to pair";break;
    case MGLS_EV_SESSION_ENDED:
        ++diag.ev_ended;diag.last_event="session_ended";
        state=giga_config_provisioned()?"Paired":"Ready to pair";break;
    default:break;
    }
}
// ArduinoBLE handlers only queue: they also run from HCI polling inside a
// notification, i.e. inside a core call that must not be re-entered.
static void queueEvent(mg_giga::BleEventQueue::Kind kind,const uint8_t *data,size_t len) {
    if(coreDepth>0)++diag.deferred_in_core;
    (void)bleEvents.push(kind,data,len);
}
static void onConnect(BLEDevice central) {
    if(peer && peer.connected() && central!=peer) {central.disconnect();return;}
    peer=central;quietConnection=!mg_giga::setup_connection_allowed(giga_config_provisioned(),discovery,gadgetOn);
    closeRequested=false;closeTimer.cancel();uint8_t raw[6];attHandle=0xffff;
    if(parseAddress(central.address(),raw,true)) {
        attHandle=ATT.connectionHandle(0,raw);if(attHandle==0xffff)attHandle=ATT.connectionHandle(1,raw);
    }
    // Handlers still only queue: reject a cached reconnect in the main poll,
    // never re-enter the setup core or erase its durable pairing here.
    const uint8_t blocked=quietConnection?1:0;
    queueEvent(mg_giga::BleEventQueue::Connect,&blocked,1);
    if(!quietConnection)giga_gadget_link_up(attHandle);   // the musegadgets client, if it is one
}
static void onDisconnect(BLEDevice central) {
    if(central!=peer)return;
    diag.last_disconnect_status=HCI.lastDisconnectStatus();diag.last_disconnect_reason=HCI.lastDisconnectReason();
    diag.hci_disconnects=HCI.disconnectCount();diag.hci_malformed_disconnects=HCI.disconnectMalformed();
    peer=BLEDevice();attHandle=0xffff;rotateNeeded=true;fastAdvertisementSince=millis();
    queueEvent(mg_giga::BleEventQueue::Disconnect,nullptr,0);
    giga_gadget_link_down();
}
static void onSetupWrite(BLEDevice, BLECharacteristic characteristic) {
    if(quietConnection)return; // no setup outside the explicit window
    uint8_t bytes[512];int n=characteristic.readValue(bytes,sizeof(bytes));
    if(n>0)queueEvent(mg_giga::BleEventQueue::SetupRx,bytes,(size_t)n);
    memset(bytes,0,sizeof(bytes));
}
static void onTxSubscribed(BLEDevice, BLECharacteristic) {++diag.subscribes;}
static void onTxUnsubscribed(BLEDevice, BLECharacteristic) {++diag.unsubscribes;}
// A new link: TX is not subscribed yet (ArduinoBLE clears CCCDs when the
// last link ends), so this stores the current status as the TX value
// without notifying: a read before the first notification returns it. Later
// reads return the last notified message whole (writeValue keeps it whole).
// No read handler: ArduinoBLE sizes a read response before calling it, and
// a writeValue() inside it would also notify the subscribed phone.
static void onLinkUp() {
    char status[64];size_t n=mgls_read_status(&setupState,status,sizeof(status));
    if(!setupTx.subscribed() && n<=sizeof(status))setupTx.writeValue(reinterpret_cast<const uint8_t *>(status),n);
}
// Delivers queued BLE events to the core, in order, outside every core call.
static void drainEvents(uint32_t now) {
    mg_giga::BleEventQueue::Kind kind;size_t n=0;
    while(bleEvents.pop(kind,eventBytes,sizeof(eventBytes),n)) {
        switch(kind) {
        case mg_giga::BleEventQueue::Connect:
            ++diag.connects;
            trace.link_reset();lastSetupActivity=now;
            quietConnection=n==1 && eventBytes[0]!=0;
            if(quietConnection) {++diag.blocked_connections;diag.last_event="setup_only_reconnect_blocked";break;}
            {CoreCall c;mgls_connected(&setupState,now);}
            onLinkUp();break;
        case mg_giga::BleEventQueue::Disconnect:
            ++diag.disconnects;trace.link_reset();
            {CoreCall c;mgls_disconnected(&setupState);}
            quietConnection=false;closeRequested=false;closeTimer.cancel();
            break;
        case mg_giga::BleEventQueue::SetupRx:
            if(quietConnection)break;
            ++diag.rx_writes;diag.rx_bytes+=n;if(n>diag.rx_max)diag.rx_max=n;
            diag.rx_last_len=(uint16_t)n;
            if(n>=3 && eventBytes[0]==0xFE) {++diag.rx_framed;diag.rx_last_idx=eventBytes[1];diag.rx_last_total=eventBytes[2];}
            else ++diag.rx_unframed;
            trace.rx_write(eventBytes,n,now);lastSetupActivity=now;
            // The core holds one complete message until mgls_poll() handles
            // it and drops a further write meanwhile ("busy"): let it handle
            // each write before the next one is delivered.
            {CoreCall c;mgls_rx(&setupState,eventBytes,n);mgls_poll(&setupState,now);}
            break;
        default:break;
        }
        memset(eventBytes,0,n);
    }
    if(bleEvents.take_overflow()) {
        // A write could not be kept: end the link rather than lose a part of
        // a message silently. The phone starts again.
        ++diag.queue_overflows;
        if(peer)peer.disconnect();
    }
}
static uint8_t advertisedFlags=0;
static void advertise(uint32_t now,bool enabled,bool gadget) {
    BLE.stopAdvertise();advertisingEnabled=false;advertisingGadget=gadget;
    lastAdvertisement=now;rotateNeeded=false;
    if(!enabled) {diag.advertise_rc=0;diag.advertise_config_ok=true;return;}
    advertisedFlags=mg_giga::community_setup_flags(mgls_adv_flags(giga_config_provisioned()),MGLS_ADV_FLAG_GADGET,gadgetOn);
    BLE.setAdvertisingInterval(advertisingInterval);
    // Each payload whole (never one's fields left in the other's): Link
    // setup is its service and FF FF <flags>; musegadgets is its service
    // alone (protocols/mgcommands.h, Advertising). The name in the scan response.
    BLEAdvertisingData adv,scan;
    bool configured=gadget?adv.setAdvertisedServiceUuid(MG_SERVICE_UUID):
        (adv.setManufacturerData(0xffff,&advertisedFlags,1) && adv.setAdvertisedService(setupService));
    configured=scan.setLocalName(name) && configured;
    BLE.setAdvertisingData(adv);BLE.setScanResponseData(scan);
    diag.advertise_config_ok=configured;
    diag.advertise_rc=configured?BLE.advertise():0;
    advertisingEnabled=diag.advertise_rc!=0;
    if(diag.advertise_rc)++diag.adv_ok;else ++diag.adv_fail;
    if(gadget)++diag.adv_gadget;else ++diag.adv_setup;
}
bool giga_pairing_begin() {
    if(ready)return true;
    if(giga_config_unknown()) {state="User storage unavailable";return false;}
    if(configView) {giga_free(configView);configView=nullptr;}
    configView=static_cast<GigaConfig *>(giga_alloc(sizeof(GigaConfig)));if(!configView)return false;
    auto fail=[](const char *reason) {
        state=reason;BLE.end();
        if(configView) {memset(configView,0,sizeof(GigaConfig));giga_free(configView);configView=nullptr;}
        return false;
    };
    if(!BLE.begin())return fail("BLE initialization failed");
    // Offer only an MTU the controller's LE ACL buffer can carry: ArduinoBLE
    // sends each notification as one ACL packet and never checks its length.
    {
        uint16_t pktLen=0;uint8_t maxPkt=0;
        if(HCI.readLeBufferSize(pktLen,maxPkt)==0) {diag.hci_le_pkt_len=pktLen;diag.hci_le_max_pkt=maxPkt;}
        diag.att_max_mtu=mg_giga::safe_att_mtu(diag.hci_le_pkt_len);
        ATT.setMaxMtu(diag.att_max_mtu);
    }
    bleEvents.clear();
    // The musegadgets services first, so setup's device_info and the
    // advertising flags describe what is really served.
    gadgetOn=mg_giga::kBleGadgetService && giga_gadget_begin();
    if(mg_giga::kBleGadgetService && !gadgetOn)giga_log().println("MG_GIGA ERROR gadget_service: Wi-Fi-only profile");
    if(!parseAddress(BLE.address(),address,false) || !giga_config_address(address))return fail("Stable identity storage failed");
    snprintf(nodeId,sizeof(nodeId),"homelink-%02x%02x%02x",address[3],address[4],address[5]);
    snprintf(deviceId,sizeof(deviceId),"hatch-link:%02x:%02x:%02x:%02x:%02x:%02x",address[0],address[1],address[2],address[3],address[4],address[5]);
    if(!mgls_format_name(name,sizeof(name),"GIGA",address))return fail("Pairing name failed");
    setupConfig.bd_addr=address;setupConfig.node_id=nodeId;setupConfig.device_id=deviceId;
    setupConfig.firmware_version=MG_GIGA_FIRMWARE_VERSION;setupConfig.mgcommands=gadgetOn?1:0;
    setupConfig.wifi_mode=MGLS_WIFI_OPTIONAL;setupConfig.build_sha=MG_GIGA_BUILD_SHA;
    setupConfig.wifi_validate=validateWifi;setupConfig.wifi_join=joinWifi;
    setupConfig.wifi_scan=scanWifi;setupConfig.wifi_cancel=cancelWifi;
    setupConfig.borrow=borrow;setupConfig.release=release;setupConfig.notify=notifySetup;setupConfig.disconnect=disconnect;
    setupConfig.random=giga_secure_random;setupConfig.commit=commitPair;setupConfig.erase=erasePair;
    setupConfig.sdk_token=sdkToken;setupConfig.event=event;setupConfig.set_up=isSetUp;setupConfig.may_prompt=mayPrompt;
    if(mgls_init(&setupState,&setupConfig)!=MGLS_OK)return fail("Pairing hook configuration failed");
    setupService.addCharacteristic(setupRx);setupService.addCharacteristic(setupTx);
    informationService.addCharacteristic(manufacturer);informationService.addCharacteristic(model);informationService.addCharacteristic(revision);
    manufacturer.writeValue("Arduino");model.writeValue("GIGA R1 WiFi");revision.writeValue(MG_GIGA_FIRMWARE_VERSION);
    BLE.addService(setupService);BLE.addService(informationService);
    // The Wi-Fi-only profile (MG_GIGA_BLE_GADGET=0) serves no MG Control/Data,
    // Battery or Nordic UART: merely hiding its advertising would still expose
    // a cached Bluetooth accessory when a phone reconnects directly.
    setupTx.setEventHandler(BLESubscribed,onTxSubscribed);setupTx.setEventHandler(BLEUnsubscribed,onTxUnsubscribed);
    setupRx.setEventHandler(BLEWritten,onSetupWrite);
    BLE.setEventHandler(BLEConnected,onConnect);BLE.setEventHandler(BLEDisconnected,onDisconnect);
    BLE.setDeviceName(name);ready=true;
    state=giga_config_provisioned()?"Paired":"Ready to pair";
    uint32_t now=millis();fastAdvertisementSince=now;
    auto plan=mg_giga::advertising_plan(giga_config_provisioned(),discovery,now,fastAdvertisementSince,gadgetOn);
    advertisingInterval=plan.interval;advertise(now,plan.enabled,plan.gadget);return true;
}
void giga_pairing_poll(uint32_t now) {
    if(!ready)return;
    polling=true;BLE.poll();polling=false;
    drainEvents(now);
    diag.mtu=mtu();
    {CoreCall c;mgls_mtu_changed(&setupState,diag.mtu);mgls_poll(&setupState,now);}
    drainEvents(now);
    giga_gadget_poll(millis());   // the musegadgets protocol: its own queue, after the link events
    // Notifications above update activity with millis(); the loop's entry
    // timestamp may now be older. Re-sample before every idle/deadline guard.
    now=millis();
    trace.expire(now,mg_giga::kStaleLinkMs);
    if(BLE.connected()) {
        mg_giga::LinkState l;l.connected=true;l.provisioned=giga_config_provisioned();
        l.session=mgls_session_active(&setupState);l.armed=mgls_confirm_armed(&setupState);
        l.idle_ms=mg_giga::activity_age(now,lastSetupActivity);
        if(mg_giga::link_droppable(l,mg_giga::kStaleLinkMs) && peer) {
            ++diag.stale_disconnects;diag.last_event="stale_link_dropped";
            lastSetupActivity=now;peer.disconnect();
        }
    }
    if(discovery && (uint32_t)(now-discoveryStart)>=kDiscoveryMs)discovery=false;
    bool quiescent=mg_giga::setup_link_quiescent(giga_config_provisioned(),discovery,
        mgls_session_active(&setupState),mgls_confirm_armed(&setupState),mgls_idle(&setupState),gadgetOn);
    bool closeDue=closeTimer.due(quiescent,now);
    if(peer && peer.connected() && !closeRequested && (quietConnection || closeDue)) {
        closeRequested=true;++diag.setup_only_disconnects;diag.last_event="setup_only_closed";
        peer.disconnect(); // credential/identity/cloud registration are untouched
    }
    auto plan=mg_giga::advertising_plan(giga_config_provisioned(),discovery,now,fastAdvertisementSince,
        gadgetOn,giga_gadget_wants_fast_advertising());
    if(!plan.enabled && advertisingEnabled)advertise(now,false,false);
    else if(plan.enabled && !BLE.connected() && (rotateNeeded || !advertisingEnabled || advertisingInterval!=plan.interval ||
                                                 advertisingGadget!=plan.gadget)) {
        advertisingInterval=plan.interval;advertise(now,true,plan.gadget);
    }
}
bool giga_pairing_ready() {return ready;}
// Between the steps of a long draw (the main loop's own thread): the radio's
// receive ring drained into the handlers' queues, nothing else. Handlers
// only queue, so nothing here runs the setup core or the protocol.
void giga_pairing_service() {
    if(!ready || polling || coreDepth>0)return;
    static uint32_t last=0;uint32_t now=micros();
    if(static_cast<uint32_t>(now-last)<2000u)return;
    last=now;polling=true;BLE.poll();polling=false;
    giga_gadget_service();   // and what the radio brought: answered now, not after the draw
}
bool giga_pairing_active() {return ready && mgls_session_active(&setupState);}
bool giga_pairing_pending() {return ready && mgls_confirm_armed(&setupState);}
void giga_pairing_confirm_touch() {if(giga_pairing_pending()) {CoreCall c;(void)mgls_confirm_gesture(&setupState);}}
static void printNewTrace();
bool giga_pairing_request_discovery(uint32_t now) {
    now=millis();
    if(!ready || mgls_confirm_armed(&setupState) || mgls_session_active(&setupState)) {++diag.discovery_refused;return false;}
    if(BLE.connected() && !giga_config_provisioned()) {
        // Only a stale link (no session, no prompt, quiet for a while) is
        // cleared; an active setup is never interrupted.
        mg_giga::LinkState l;l.connected=true;l.provisioned=false;
        l.session=mgls_session_active(&setupState);l.armed=false;l.idle_ms=mg_giga::activity_age(now,lastSetupActivity);
        if(!mg_giga::link_droppable(l,mg_giga::kDiscoveryClearIdleMs) || !peer) {++diag.discovery_refused;return false;}
        ++diag.discovery_cleared;diag.last_event="stale_link_cleared";
        lastSetupActivity=now;peer.disconnect();
    }
    ++diag.discovery_requests;discovery=true;discoveryStart=now;fastAdvertisementSince=now;
    if(!BLE.connected()) {advertisingInterval=mg_giga::kAdvSetup;advertise(now,true,false);}
    return true;
}
void giga_pairing_print_diagnostics() {
    GigaPairingDiag d;giga_pairing_diagnostics(d);
    giga_log().print("MG_GIGA PAIRING stage=");giga_log().print(d.last_event);
    giga_log().print(" linked=");giga_log().print(d.linked?1:0);giga_log().print(" session=");giga_log().print(d.session_active?1:0);
    giga_log().print(" armed=");giga_log().print(d.confirm_armed?1:0);giga_log().print(" tx_sub=");giga_log().print(d.tx_subscribed?1:0);
    giga_log().print(" conn=");giga_log().print(d.connects);giga_log().print(" disc=");giga_log().print(d.disconnects);
    giga_log().print(" disc_status=");giga_log().print(d.last_disconnect_status);giga_log().print(" disc_reason=");giga_log().print(d.last_disconnect_reason);
    giga_log().print(" hci_disc=");giga_log().print(d.hci_disconnects);giga_log().print(" hci_disc_malformed=");giga_log().print(d.hci_malformed_disconnects);
    giga_log().print(" sub=");giga_log().print(d.subscribes);giga_log().print(" unsub=");giga_log().print(d.unsubscribes);
    giga_log().print(" mtu=");giga_log().print(d.mtu);giga_log().print(" mtu_max=");giga_log().print(d.att_max_mtu);
    giga_log().print(" le_pkt=");giga_log().print(d.hci_le_pkt_len);giga_log().print(" le_bufs=");giga_log().print(d.hci_le_max_pkt);
    giga_log().print(" rx=");giga_log().print(d.rx_writes);giga_log().print(" rx_bytes=");giga_log().print(d.rx_bytes);giga_log().print(" rx_max=");giga_log().print(d.rx_max);
    giga_log().print(" ctl=");giga_log().print(d.control_writes);giga_log().print(" q_over=");giga_log().print(d.queue_overflows);
    giga_log().print(" deferred=");giga_log().print(d.deferred_in_core);
    giga_log().print(" tx_ok=");giga_log().print(d.tx_ok);giga_log().print(" tx_again=");giga_log().print(d.tx_again);
    giga_log().print(" tx_fail=");giga_log().print(d.tx_fail);giga_log().print(" tx_cut=");giga_log().print(d.tx_truncated);
    giga_log().print(" tx_bytes=");giga_log().print(d.tx_bytes);giga_log().print(" tx_max=");giga_log().print(d.tx_max);
    giga_log().print(" ws_borrow=");giga_log().print(d.borrows);giga_log().print(" ws_fail=");giga_log().print(d.borrow_failures);
    giga_log().print(" ws_release=");giga_log().print(d.releases);
    giga_log().print(" ev_start=");giga_log().print(d.ev_started);giga_log().print(" ev_armed=");giga_log().print(d.ev_armed);
    giga_log().print(" ev_confirmed=");giga_log().print(d.ev_confirmed);giga_log().print(" ev_timeout=");giga_log().print(d.ev_timeout);
    giga_log().print(" ev_ended=");giga_log().print(d.ev_ended);giga_log().print(" ev_prov=");giga_log().print(d.ev_provisioned);
    giga_log().print(" ev_store_fail=");giga_log().print(d.ev_storage_failed);giga_log().print(" ev_no_sdk=");giga_log().print(d.ev_no_sdk_token);
    giga_log().print(" discovery=");giga_log().print(d.discovery_active?1:0);giga_log().print(" disc_req=");giga_log().print(d.discovery_requests);
    giga_log().print(" adv_setup=");giga_log().print(d.adv_setup);giga_log().print(" adv_gadget=");giga_log().print(d.adv_gadget);
    giga_log().print(" adv_rc=");giga_log().print(d.advertise_rc);giga_log().print(" adv_config=");giga_log().print(d.advertise_config_ok?1:0);
    giga_log().print(" adv_ok=");giga_log().print(d.adv_ok);giga_log().print(" adv_fail=");giga_log().print(d.adv_fail);
    giga_log().print(" ble_rx_ring=");giga_log().print(d.ble_rx_ring);
    giga_log().print(" hci_pending=");giga_log().print(HCI.pendingPackets());
    giga_log().print(" hci_flushed=");giga_log().print(HCI.pendingFlushed());
    giga_log().print(" hci_frag=");giga_log().print(HCI.aclFragments());
    giga_log().print(" hci_orphan=");giga_log().print(HCI.aclOrphans());
    giga_log().print(" hci_stale=");giga_log().print(HCI.aclStale());
    giga_log().print(" hci_overflow=");giga_log().print(HCI.aclOverflows());
    giga_log().print(" hci_nest=");giga_log().print(HCI.dispatchDepthMax());
    giga_log().print(" hci_deferred=");giga_log().print(HCI.aclDeferred());
    giga_log().print(" hci_defer_drops=");giga_log().print(HCI.aclDeferDrops());
    giga_log().print(" hci_defer_most=");giga_log().print(HCI.aclDeferMost());
    giga_log().print(" hci_waits=");giga_log().print(HCI.aclWaits());
    giga_log().print(" hci_wait_max_ms=");giga_log().print(HCI.aclWaitMaxMs());
    giga_log().print(" hci_rx_drops=");giga_log().print(mg_giga_hci_rx_drops());
    giga_log().print(" hci_rx_drop_bytes=");giga_log().print(mg_giga_hci_rx_drop_bytes());
    giga_log().print(" hci_rx_peak=");giga_log().print(mg_giga_hci_rx_peak());
    giga_log().print(" adv_interval_units=");giga_log().print(advertisingInterval);
    giga_log().print(" adv_service=");giga_log().print(!advertisingEnabled?"off":advertisingGadget?"gadget":"setup");
    giga_log().print(" adv_enabled=");giga_log().print(advertisingEnabled?1:0);
    giga_log().print(" adv_flags=");giga_log().print(advertisedFlags);
    giga_log().print(" ble_gadget=");giga_log().print(gadgetOn?1:0);
    giga_log().print(" setup_closed=");giga_log().print(d.setup_only_disconnects);
    giga_log().print(" blocked_conn=");giga_log().print(d.blocked_connections);
    giga_log().print(" rx_framed=");giga_log().print(d.rx_framed);giga_log().print(" rx_unframed=");giga_log().print(d.rx_unframed);
    giga_log().print(" rx_last=");giga_log().print(d.rx_last_idx);giga_log().print('/');giga_log().print(d.rx_last_total);
    giga_log().print(':');giga_log().print(d.rx_last_len);
    giga_log().print(" rx_pending=");giga_log().print(d.rx_pending_next);giga_log().print('/');giga_log().print(d.rx_pending_total);
    giga_log().print(':');giga_log().print(d.rx_pending_bytes);giga_log().print(" rx_pending_ms=");giga_log().print(d.rx_pending_age_ms);
    giga_log().print(" stale_drops=");giga_log().print(d.stale_disconnects);giga_log().print(" disc_cleared=");giga_log().print(d.discovery_cleared);
    giga_log().print(" idle_ms=");giga_log().print(d.linked?mg_giga::activity_age(millis(),lastSetupActivity):0);
    giga_log().print(" traced=");giga_log().print(trace.total());giga_log().print(" rx_lost=");giga_log().print(trace.rx_fragments_lost);
    giga_log().print(" tx_lost=");giga_log().println(trace.tx_fragments_lost);
    printNewTrace();
}
static uint32_t tracePrinted=0;
static void printTraceEntry(size_t i,uint32_t seq) {
        const mg_giga::SetupTraceEntry &e=trace.at(i);
        giga_log().print("MG_GIGA PAIRTRACE seq=");giga_log().print(seq);
        giga_log().print(" dir=");giga_log().print(e.dir=='R'?"rx":"tx");giga_log().print(" bytes=");giga_log().print(e.bytes);
        giga_log().print(" writes=");giga_log().print(e.writes);giga_log().print(" framed=");giga_log().print(e.framed);
        giga_log().print(" parse=");giga_log().print(e.parse);giga_log().print(" kind=");giga_log().print(e.kind);
        giga_log().print(" fields=");giga_log().print(e.fields[0]?e.fields:"-");
        giga_log().print(" safe=");giga_log().println(e.safe[0]?e.safe:"-");
}
static void printNewTrace() {
    uint32_t total=trace.total();
    uint32_t pending=total-tracePrinted;
    if(pending>trace.size())pending=trace.size();  // older ones were overwritten
    for(size_t i=trace.size()-pending;i<trace.size();i++)printTraceEntry(i,total-(uint32_t)(trace.size()-i));
    tracePrinted=total;
}
void giga_pairing_print_trace() {
    for(size_t i=0;i<trace.size();i++)printTraceEntry(i,trace.total()-(uint32_t)(trace.size()-i));
    tracePrinted=trace.total();
    giga_log().print("MG_GIGA PAIRTRACE end entries=");giga_log().print((unsigned)trace.size());
    giga_log().print(" rx_lost=");giga_log().print(trace.rx_fragments_lost);giga_log().print(" tx_lost=");giga_log().println(trace.tx_fragments_lost);
}
void giga_pairing_diagnostics(GigaPairingDiag &out) {
    out=diag;
    out.linked=ready && BLE.connected();
    out.ble_rx_ring=MG_GIGA_BLE_RX_RING;
    trace.rx_pending(out.rx_pending_next,out.rx_pending_total,out.rx_pending_bytes,millis(),out.rx_pending_age_ms);
    out.discovery_active=discovery;
    out.tx_subscribed=ready && setupTx.subscribed();
    out.session_active=ready && mgls_session_active(&setupState);
    out.confirm_armed=ready && mgls_confirm_armed(&setupState);
}
const char *giga_pairing_status() {return state;}
void giga_pairing_disconnect() {if(peer)peer.disconnect();}
void giga_pairing_forget() {forgetPairing();}
const char *giga_node_id() {return nodeId;}
const char *giga_device_id() {return deviceId;}
