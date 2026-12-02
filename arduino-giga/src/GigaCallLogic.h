/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// The call the gadget shows (protocols/mgcommands.h, Live call). The phone
// (the Muse app) holds the call with the Muse over its own session; the
// gadget asks for it, shows its state and its picture, and ends it. The same
// phases, deadlines and banners as the ESP32 SDK's call screen
// (esp32/components/muse/muse_call.c, muse_call_backstop.h). No Arduino or
// Mbed here: host tests drive it on a fake clock.
#include "GigaUiLogic.h"
#include <stdint.h>
namespace mg_giga {
// mg_live_call_state_t (protocols/mgcommands.h).
enum : uint8_t {CallStateIdle=0,CallStateConnecting=1,CallStateLive=2,CallStateEnded=3,CallStateFailed=4};
// mg_live_call_failure_reason_t: the phone needs its user first.
enum : uint8_t {CallFailureSetupRequired=1};
enum class CallPhase : uint8_t {None,Asked,Connecting,Live};
// Why the last call ended (diagnostics; numbers only).
enum class CallEnd : uint8_t {None=0,UserTap=1,NoAnswer=2,Backstop=3,PhoneEnded=4,PhoneFailed=5,SetupRequired=6,LinkLost=7};
inline constexpr uint32_t CallAnswerMaxMs=30000;      // no answer to the start: "No answer"
inline constexpr uint32_t CallConnectingMaxMs=60000;  // connecting with nothing newer: the gadget ends it
inline constexpr uint32_t CallNoPictureMs=5000;       // live (or stalled) this long with no picture
inline constexpr uint32_t BannerEndedMs=1500,BannerProblemMs=3000,BannerSetupMs=5000;
inline constexpr const char *BannerSetupText="Open the Muse app to finish setting up calls";
class CallModel {
public:
    enum class Request : uint8_t {None,Start,End};
    // The user's tap on CALL: no call starts one (pending until a phone
    // answers); any call, asked, connecting or live, ends.
    Request tap(uint32_t now) {
        if(phase_==CallPhase::None) {
            phase_=CallPhase::Asked;asked_=now;started_=now;banner_=nullptr;picture_=false;++calls_;
            end_=CallEnd::None;endReason_=0;return Request::Start;
        }
        end_=CallEnd::UserTap;finish("Call ended",BannerEndedMs,now);return Request::End;
    }
    // The phone's state for the call (ops.live_call), whichever side began it;
    // reason: the failure reason that came with failed (0: none).
    void client(uint8_t state,uint8_t reason,uint32_t now) {
        switch(state) {
        case CallStateConnecting:
            if(phase_==CallPhase::None) {banner_=nullptr;picture_=false;++calls_;started_=now;end_=CallEnd::None;endReason_=0;}
            connecting_=now;phase_=CallPhase::Connecting;break;  // every connecting restarts the 60 s
        case CallStateLive:
            if(phase_==CallPhase::None) {banner_=nullptr;picture_=false;++calls_;started_=now;end_=CallEnd::None;endReason_=0;}
            if(phase_!=CallPhase::Live) {phase_=CallPhase::Live;live_=now;}
            break;
        case CallStateEnded:
            if(phase_!=CallPhase::None) {end_=CallEnd::PhoneEnded;endPhase_=phase_;finish("Call ended",BannerEndedMs,now);}
            break;
        case CallStateFailed:
            if(phase_==CallPhase::None)break;
            endPhase_=phase_;endReason_=reason;
            if(reason==CallFailureSetupRequired) {end_=CallEnd::SetupRequired;finish(BannerSetupText,BannerSetupMs,now);}
            else {end_=CallEnd::PhoneFailed;finish(phase_==CallPhase::Live?"Call dropped":"Couldn't start the call",BannerProblemMs,now);}
            break;
        default:
            // Idle: a start the phone hasn't answered stays pending; a call it
            // had is over (it went away).
            if(phase_==CallPhase::Connecting || phase_==CallPhase::Live) {
                end_=CallEnd::LinkLost;endPhase_=phase_;
                finish(phase_==CallPhase::Live?"Call dropped":"Couldn't start the call",BannerProblemMs,now);
            }
            break;
        }
    }
    // The gadget's own deadlines: End when it must end the call itself.
    Request tick(uint32_t now) {
        if(phase_==CallPhase::Asked && static_cast<uint32_t>(now-asked_)>CallAnswerMaxMs) {
            end_=CallEnd::NoAnswer;endPhase_=phase_;finish("No answer",BannerProblemMs,now);return Request::End;
        }
        if(phase_==CallPhase::Connecting && static_cast<uint32_t>(now-connecting_)>CallConnectingMaxMs) {
            end_=CallEnd::Backstop;endPhase_=phase_;finish("Couldn't start the call",BannerProblemMs,now);return Request::End;
        }
        return Request::None;
    }
    // The call's first (or any) picture reached the panel.
    void picture(uint32_t now) {if(phase_!=CallPhase::None) {picture_=true;lastPicture_=now;}}
    CallPhase phase() const {return phase_;}
    bool active() const {return phase_!=CallPhase::None;}
    bool live() const {return phase_==CallPhase::Live;}
    bool has_picture() const {return picture_;}
    uint32_t live_ms(uint32_t now) const {return phase_==CallPhase::Live?now-live_:0;}
    uint32_t calls() const {return calls_;}
    CallEnd last_end() const {return end_;}
    CallPhase last_end_phase() const {return endPhase_;}
    uint8_t last_fail_reason() const {return endReason_;}
    uint32_t last_duration_ms() const {return lastDuration_;}
    // The end or problem banner while it shows (nullptr otherwise).
    const char *banner(uint32_t now) const {
        return banner_ && static_cast<int32_t>(bannerUntil_-now)>0?banner_:nullptr;
    }
    // The calling screen's line until the call's first picture (nullptr once
    // the picture shows). clientReady: a phone is connected and listening.
    const char *calling_text(bool clientReady,uint32_t now) const {
        if(phase_==CallPhase::None || picture_)return nullptr;
        if(phase_==CallPhase::Asked && !clientReady)return "Waiting for phone...";
        if(phase_==CallPhase::Live && static_cast<uint32_t>(now-live_)>=CallNoPictureMs)return "No picture from the phone";
        return "Calling...";
    }
    // A live call whose picture stopped for a while (the stream stalled).
    bool picture_stalled(uint32_t now) const {
        return phase_==CallPhase::Live && picture_ && static_cast<uint32_t>(now-lastPicture_)>=CallNoPictureMs;
    }
    CallButtonMode button(bool available) const {
        if(phase_==CallPhase::Live)return CallButtonMode::Live;
        if(phase_!=CallPhase::None)return CallButtonMode::Calling;
        return available?CallButtonMode::Idle:CallButtonMode::Unavailable;
    }
private:
    void finish(const char *text,uint32_t ms,uint32_t now) {
        if(end_==CallEnd::UserTap)endPhase_=phase_;
        lastDuration_=now-started_;
        phase_=CallPhase::None;banner_=text;bannerUntil_=now+ms;picture_=false;
    }
    CallPhase phase_=CallPhase::None;
    uint32_t asked_=0,connecting_=0,live_=0,lastPicture_=0,bannerUntil_=0,calls_=0,started_=0,lastDuration_=0;
    CallEnd end_=CallEnd::None;CallPhase endPhase_=CallPhase::None;uint8_t endReason_=0;
    const char *banner_=nullptr;
    bool picture_=false;
};
}
