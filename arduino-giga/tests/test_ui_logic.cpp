/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaUiLogic.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>
int main() {
    using namespace mg_giga;
    assert(ui_action(700,335,false)==UiAction::Pair);
    assert(ui_action(700,335,true)==UiAction::None);
    assert(ui_action(400,240,true)==UiAction::Confirm);
    assert(ui_action(479,240,true)==UiAction::None);
    assert(ui_action(322,240,true)==UiAction::Confirm);
    assert(ui_action(700,60,false)==UiAction::Idle);
    assert(ui_action(700,150,false)==UiAction::Thinking);
    assert(ui_action(700,245,false)==UiAction::Happy);
    assert(ui_action(-1,335,false)==UiAction::None);
    assert(ui_action(800,335,false)==UiAction::None);
    assert(ui_action(700,366,false)==UiAction::None);
    for(bool paired:{false,true})for(bool connected:{false,true}) {
        PairButtonState b=pair_button_state(paired,connected);
        assert(b.disabled==(paired && connected));
        assert(!strcmp(b.label,b.disabled?"PAIRED":"PAIR"));
        assert(ui_action(700,335,false,false,b.disabled)==(b.disabled?UiAction::None:UiAction::Pair));
        assert(ui_action(700,60,false,false,b.disabled)==UiAction::Idle);
        assert(ui_action(700,150,false,false,b.disabled)==UiAction::Thinking);
        assert(ui_action(700,245,false,false,b.disabled)==UiAction::Happy);
        assert(ui_action(720,422,false,true,b.disabled)==UiAction::Talk);
        assert(ui_action(400,430,false,true,b.disabled)==UiAction::Caption);
        assert(ui_action(400,240,true,true,b.disabled)==UiAction::Confirm);
        if(b.disabled)assert(b.background==0x4208 && b.foreground==0x9cd3);
    }
    puts("PASS: connected PAIRED label/grey/disabled state, offline Pair, expression/mic/caption and confirmation bounds");
}
