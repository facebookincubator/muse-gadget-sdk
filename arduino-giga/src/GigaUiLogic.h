/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include "GigaAudioUiLogic.h"
namespace mg_giga {
// The right-hand column (landscape 800 x 480): CALL on top, PAIR in the
// middle and the grey HOLD TO TALK circle below (GigaAudioUiLogic.h).
enum class UiAction {None,Call,Pair,Confirm,Talk,Caption,Happy};
struct Rect {int x,y,w,h;bool contains(int px,int py) const {return px>=x && px<x+w && py>=y && py<y+h;}};
inline constexpr Rect CallButton{650,24,140,122};
inline constexpr Rect PairButton{650,164,140,58};
struct PairButtonState {
    const char *label;
    uint16_t background,foreground;
    bool disabled;
};
inline PairButtonState pair_button_state(bool paired,bool connected) {
    bool disabled=paired && connected;
    constexpr uint16_t Grey=0x4208,DimText=0x9cd3,PairBlue=0x4a5f,White=0xffff;
    return {disabled?"PAIRED":"PAIR",disabled?Grey:PairBlue,disabled?DimText:White,disabled};
}
// What the CALL button shows. idle: green handset "CALL"; calling: the start
// is out (asked or connecting), tapping again cancels it; live: red hang-up
// icon "HANG UP". unavailable: no call possible (not paired, or a build
// without the musegadgets service): grey and inert.
enum class CallButtonMode {Unavailable,Idle,Calling,Live};
struct CallButtonState {
    const char *label;
    uint16_t background,foreground;
    bool hangup_icon,disabled;
};
inline CallButtonState call_button_state(CallButtonMode m) {
    constexpr uint16_t Green=0x0d27,Amber=0xb3a0,Red=0xc8a3,Grey=0x4208,DimText=0x9cd3,White=0xffff;
    switch(m) {
    case CallButtonMode::Idle:return {"CALL",Green,White,false,false};
    case CallButtonMode::Calling:return {"CALLING",Amber,White,false,false};
    case CallButtonMode::Live:return {"HANG UP",Red,White,true,false};
    default:return {"CALL",Grey,DimText,false,true};
    }
}
inline UiAction ui_action(int x,int y,bool confirmation,bool caption=false,bool pairDisabled=false,bool callDisabled=false) {
    if(x<0 || x>=800 || y<0 || y>=480)return UiAction::None;
    if(confirmation) {
        int dx=x-400,dy=y-240;
        return dx*dx+dy*dy<=78*78?UiAction::Confirm:UiAction::None;
    }
    if(talk_hit(x,y))return UiAction::Talk;
    if(caption && x>=160 && x<640 && y>=366)return UiAction::Caption;
    if(CallButton.contains(x,y))return callDisabled?UiAction::None:UiAction::Call;
    if(PairButton.contains(x,y))return pairDisabled?UiAction::None:UiAction::Pair;
    return x>=160 && x<640?UiAction::Happy:UiAction::None;
}
// The handset glyph, in a size x size box: true where the icon is drawn.
// The hang-up glyph is a receiver lying on its cradle (bar on top, the two
// pads below); the call glyph is the same receiver turned 225 degrees, the
// pads toward the upper right. Rounded-rectangle tests, no font needed.
inline bool handset_pixel(int px,int py,int size,bool hangup) {
    float s=size/48.0f;
    float u=(px+0.5f)-size*0.5f,v=(py+0.5f)-size*0.5f;
    if(!hangup) {
        // Rotate the sample back by 225 degrees (cos = sin = -sqrt(1/2)).
        constexpr float c=-0.70710678f,sn=-0.70710678f;
        float ru=c*u+sn*v,rv=-sn*u+c*v;u=ru;v=rv;
    }
    u/=s;v/=s;
    auto inRound=[](float x,float y,float cx,float cy,float w,float h,float r) {
        float qx=(x<cx?cx-x:x-cx)-(w*0.5f-r),qy=(y<cy?cy-y:y-cy)-(h*0.5f-r);
        if(qx<=0 && qy<=0)return true;
        float ox=qx>0?qx:0,oy=qy>0?qy:0;return ox*ox+oy*oy<=r*r;
    };
    return inRound(u,v,0,-6,40,11,5.5f) || inRound(u,v,-15,3,12,15,4) || inRound(u,v,15,3,12,15,4);
}
}
