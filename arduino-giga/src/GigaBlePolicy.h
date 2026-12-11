/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stdint.h>
namespace mg_giga {
// This target is a Wi-Fi community gadget, not a second BLE audio gadget.
inline constexpr bool kBleGadgetService=false;
inline uint8_t community_setup_flags(uint8_t sdkFlags,uint8_t gadgetFlag) {
    // The portable SDK's helper always marks a BLE gadget. Match the selected
    // GATT/metadata profile, retaining setup-complete and all unrelated bits.
    return kBleGadgetService?sdkFlags:static_cast<uint8_t>(sdkFlags & static_cast<uint8_t>(~gadgetFlag));
}
struct AdvertisingPlan {bool gadget=false;uint16_t interval=160;bool enabled=true;};
inline AdvertisingPlan advertising_plan(bool paired,bool discovery,uint32_t,uint32_t) {
    // BLE is setup-only: unpaired, or during an explicit Pair window.
    // Keep the initialized controller/identity, but stay radio-quiet normally.
    return {false,160,!paired || discovery};
}
inline bool setup_connection_allowed(bool paired,bool discovery) {return !paired || discovery;}
inline bool setup_link_quiescent(bool paired,bool discovery,bool active,bool prompt,bool idle) {
    // auth_ok can still be pending after the core's session becomes inactive.
    return paired && !discovery && !active && !prompt && idle;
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
