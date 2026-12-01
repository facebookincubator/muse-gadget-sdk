/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include "GigaAudioUiLogic.h"
namespace mg_giga {
enum class UiAction {None,Idle,Thinking,Happy,Pair,Confirm,Talk,Caption};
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
inline UiAction ui_action(int x,int y,bool confirmation,bool caption=false,bool pairDisabled=false) {
    if(x<0 || x>=800 || y<0 || y>=480)return UiAction::None;
    if(confirmation) {
        int dx=x-400,dy=y-240;
        return dx*dx+dy*dy<=78*78?UiAction::Confirm:UiAction::None;
    }
    if(talk_hit(x,y))return UiAction::Talk;
    if(caption && x>=160 && x<640 && y>=366)return UiAction::Caption;
    if(x>=658 && x<782) {
        if(y>=40 && y<96)return UiAction::Idle;
        if(y>=130 && y<186)return UiAction::Thinking;
        if(y>=220 && y<276)return UiAction::Happy;
        if(y>=310 && y<366)return pairDisabled?UiAction::None:UiAction::Pair;
    }
    return x>=160 && x<640?UiAction::Happy:UiAction::None;
}
}
