/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaUiLogic.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>
int main() {
    using namespace mg_giga;
    // The right-hand column, top to bottom: CALL, PAIR, HOLD TO TALK.
    assert(ui_action(720,80,false)==UiAction::Call);
    assert(ui_action(720,190,false)==UiAction::Pair);
    assert(ui_action(TalkX,TalkY,false)==UiAction::Talk);
    assert(ui_action(720,190,true)==UiAction::None);
    assert(ui_action(720,80,true)==UiAction::None);
    assert(ui_action(400,240,true)==UiAction::Confirm);
    assert(ui_action(479,240,true)==UiAction::None);
    assert(ui_action(322,240,true)==UiAction::Confirm);
    assert(ui_action(400,240,false)==UiAction::Happy);   // a tap on the avatar
    assert(ui_action(-1,190,false)==UiAction::None);
    assert(ui_action(800,190,false)==UiAction::None);
    assert(ui_action(720,150,false)==UiAction::None);    // between CALL and PAIR
    assert(ui_action(720,10,false)==UiAction::None);     // above CALL
    assert(ui_action(720,80,false,false,false,true)==UiAction::None);   // no call possible: inert
    for(bool paired:{false,true})for(bool connected:{false,true}) {
        PairButtonState b=pair_button_state(paired,connected);
        assert(b.disabled==(paired && connected));
        assert(!strcmp(b.label,b.disabled?"PAIRED":"PAIR"));
        assert(ui_action(720,190,false,false,b.disabled)==(b.disabled?UiAction::None:UiAction::Pair));
        assert(ui_action(720,80,false,false,b.disabled)==UiAction::Call);
        assert(ui_action(TalkX,TalkY,false,true,b.disabled)==UiAction::Talk);
        assert(ui_action(400,430,false,true,b.disabled)==UiAction::Caption);
        assert(ui_action(400,240,true,true,b.disabled)==UiAction::Confirm);
        if(b.disabled)assert(b.background==0x4208 && b.foreground==0x9cd3);
    }
    puts("PASS: CALL/PAIR/HOLD TO TALK column, connected PAIRED label/grey/disabled state, offline Pair, avatar/mic/caption and confirmation bounds");
}
