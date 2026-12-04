/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stdint.h>
// MG_GIGA_BLE_GADGET (tools/build.sh, GIGA_BLE_GADGET): 1 (the default) the
// GIGA is also a Muse Gadget over Bluetooth, for the Muse app's live call
// (GigaGadget.h): setup declares mgcommands, the Link setup flags keep the
// gadget bit (protocols/README.md, Gadget setup v2) and a set-up board
// advertises musegadgets and keeps its phone's link. 0: the 0.4.7 Wi-Fi-only
// community profile, BLE for setup only and silent once paired.
#ifndef MG_GIGA_BLE_GADGET
#define MG_GIGA_BLE_GADGET 1
#endif
namespace mg_giga {
inline constexpr bool kBleGadgetService=MG_GIGA_BLE_GADGET!=0;
inline uint8_t community_setup_flags(uint8_t sdkFlags,uint8_t gadgetFlag,bool gadget=kBleGadgetService) {
    // The portable SDK's helper always marks a BLE gadget. Match the selected
    // GATT/metadata profile, retaining setup-complete and all unrelated bits.
    return gadget?sdkFlags:static_cast<uint8_t>(sdkFlags & static_cast<uint8_t>(~gadgetFlag));
}
// gadget: the musegadgets advertisement (its service UUID), else Link setup's.
struct AdvertisingPlan {bool gadget=false;uint16_t interval=160;bool enabled=true;};
// Advertising intervals in 0.625 ms units: 100 ms before setup, 30 ms while
// fast (30 s after boot or a disconnect, or a call waits for a phone), then
// 417.5 ms (Apple's recommended pause, the SDK's companion pace).
inline constexpr uint16_t kAdvSetup=160,kAdvFast=48,kAdvSlow=668;
inline constexpr uint32_t kAdvFastMs=30000,kAdvTurnMs=1500;
inline AdvertisingPlan advertising_plan(bool paired,bool discovery,uint32_t now,uint32_t fastSince,
                                        bool gadget=kBleGadgetService,bool callWaiting=false) {
    if(!gadget) {
        // BLE is setup-only: unpaired, or during an explicit Pair window.
        // Keep the initialized controller/identity, but stay radio-quiet normally.
        return {false,kAdvSetup,!paired || discovery};
    }
    if(!paired)return {false,kAdvSetup,true};   // Link setup (0x02) until set up
    bool fast=callWaiting || static_cast<uint32_t>(now-fastSince)<kAdvFastMs;
    // A Pair window on a set-up board takes turns with Link setup (0x03)
    // every 1.5 s from the same address, so either app finds it.
    if(discovery)return {(now/kAdvTurnMs)%2u==0u,kAdvSetup,true};
    return {true,fast?kAdvFast:kAdvSlow,true};
}
inline bool setup_connection_allowed(bool paired,bool discovery,bool gadget=kBleGadgetService) {
    return gadget || !paired || discovery;
}
inline bool setup_link_quiescent(bool paired,bool discovery,bool active,bool prompt,bool idle,bool gadget=kBleGadgetService) {
    // auth_ok can still be pending after the core's session becomes inactive.
    // A gadget's link belongs to its musegadgets client: never closed here.
    return !gadget && paired && !discovery && !active && !prompt && idle;
}
class SetupCloseTimer {
public:
    bool due(bool quiescent,uint32_t now) {
        if(!quiescent) {waiting_=false;return false;}
        if(!waiting_) {waiting_=true;since_=now;return false;}
        return static_cast<uint32_t>(now-since_)>=1500u;
    }
    void cancel() {waiting_=false;}
private:
    uint32_t since_=0;
    bool waiting_=false;
};
}
