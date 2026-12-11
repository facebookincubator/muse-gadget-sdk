/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The live call's controls and phases (GigaUiLogic.h, GigaCallLogic.h) on a
// fake clock: the right-hand column's hit areas, the call model's starts,
// answers, failures, deadlines and banners (the SDK's muse_call.c rules).
#include "GigaCallLogic.h"
#include <stdio.h>
#include <string.h>
static int failures=0,checks=0;
#define CHECK(c) do {++checks;if(!(c)) {++failures;printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#c);}} while(0)
using namespace mg_giga;
static void controls() {
    // CALL, PAIR and HOLD TO TALK, top to bottom in the right-hand column.
    CHECK(ui_action(720,80,false)==UiAction::Call);
    CHECK(ui_action(651,25,false)==UiAction::Call);
    CHECK(ui_action(789,145,false)==UiAction::Call);
    CHECK(ui_action(720,80,false,false,false,true)==UiAction::None);   // unavailable: inert
    CHECK(ui_action(720,190,false)==UiAction::Pair);
    CHECK(ui_action(720,190,false,false,true)==UiAction::None);         // PAIRED: inert
    CHECK(ui_action(TalkX,TalkY,false)==UiAction::Talk);
    CHECK(ui_action(TalkX,TalkY-TalkRadius,false)==UiAction::Talk);
    CHECK(ui_action(TalkX+TalkRadius+1,TalkY,false)!=UiAction::Talk);
    // The three never overlap, and the caption band stays the canvas's.
    for(int y=0;y<480;++y)for(int x=640;x<800;++x) {
        int hits=(CallButton.contains(x,y)?1:0)+(PairButton.contains(x,y)?1:0)+(talk_hit(x,y)?1:0);
        CHECK(hits<=1);
        if(hits>1) return;
    }
    CHECK(ui_action(400,430,false,true)==UiAction::Caption);
    CHECK(ui_action(400,200,false)==UiAction::Happy);
    CHECK(ui_action(400,240,true)==UiAction::Confirm);
    CHECK(ui_action(720,80,true)==UiAction::None);   // a pairing prompt owns the screen
    CHECK(ui_action(-1,10,false)==UiAction::None && ui_action(800,10,false)==UiAction::None);
    // The button's faces.
    CHECK(!strcmp(call_button_state(CallButtonMode::Idle).label,"CALL") && !call_button_state(CallButtonMode::Idle).hangup_icon);
    CHECK(!strcmp(call_button_state(CallButtonMode::Live).label,"HANG UP") && call_button_state(CallButtonMode::Live).hangup_icon);
    CHECK(call_button_state(CallButtonMode::Unavailable).disabled);
    // The two glyphs are different shapes of the same receiver (same area).
    int call=0,hang=0,diff=0;
    for(int y=0;y<56;++y)for(int x=0;x<56;++x) {
        bool a=handset_pixel(x,y,56,false),b=handset_pixel(x,y,56,true);call+=a;hang+=b;diff+=a!=b;
    }
    CHECK(call>300 && hang>300 && diff>200);
    CHECK(call*10>hang*8 && call*8<hang*10);
}
static void phases() {
    CallModel m;
    CHECK(m.button(true)==CallButtonMode::Idle && m.button(false)==CallButtonMode::Unavailable);
    CHECK(m.tap(1000)==CallModel::Request::Start && m.phase()==CallPhase::Asked);
    CHECK(m.button(true)==CallButtonMode::Calling);
    CHECK(!strcmp(m.calling_text(false,1000),"Waiting for phone..."));
    CHECK(!strcmp(m.calling_text(true,1000),"Calling..."));
    m.client(CallStateIdle,0,1200);              // idle before the phone saw the start: still asked
    CHECK(m.phase()==CallPhase::Asked);
    m.client(CallStateConnecting,0,2000);
    CHECK(m.phase()==CallPhase::Connecting && !strcmp(m.calling_text(true,2000),"Calling..."));
    m.client(CallStateLive,0,3000);
    CHECK(m.live() && m.button(true)==CallButtonMode::Live);
    CHECK(!strcmp(m.calling_text(true,7999),"Calling..."));
    CHECK(!strcmp(m.calling_text(true,8000),"No picture from the phone"));
    m.picture(8100);
    CHECK(m.has_picture() && m.calling_text(true,8100)==nullptr);
    CHECK(!m.picture_stalled(13099) && m.picture_stalled(13100));
    CHECK(m.live_ms(13000)==10000);
    CHECK(m.tap(14000)==CallModel::Request::End && !m.active());
    CHECK(m.last_end()==CallEnd::UserTap && m.last_end_phase()==CallPhase::Live && m.last_duration_ms()==13000);
    CHECK(!strcmp(m.banner(14000),"Call ended") && m.banner(15499) && !m.banner(15500));
    CHECK(m.calls()==1);
    // The phone ends it, or it fails or drops.
    m.tap(20000);m.client(CallStateConnecting,0,20100);m.client(CallStateFailed,0,20200);
    CHECK(!m.active() && !strcmp(m.banner(20200),"Couldn't start the call") && m.banner(23199) && !m.banner(23200));
    CHECK(m.last_end()==CallEnd::PhoneFailed && m.last_end_phase()==CallPhase::Connecting && m.last_fail_reason()==0);
    m.tap(30000);m.client(CallStateLive,0,30100);m.client(CallStateFailed,0,30200);
    CHECK(!strcmp(m.banner(30200),"Call dropped"));
    m.tap(40000);m.client(CallStateFailed,CallFailureSetupRequired,40100);
    CHECK(!strcmp(m.banner(40100),BannerSetupText) && m.banner(45099) && !m.banner(45100));
    CHECK(m.last_end()==CallEnd::SetupRequired && m.last_fail_reason()==CallFailureSetupRequired);
    m.tap(50000);m.client(CallStateLive,0,50100);m.client(CallStateIdle,0,50200);   // the phone went away
    CHECK(!m.active() && !strcmp(m.banner(50200),"Call dropped"));
    CHECK(m.last_end()==CallEnd::LinkLost && m.last_end_phase()==CallPhase::Live);
    m.tap(60000);m.client(CallStateLive,0,60100);m.client(CallStateEnded,0,60200);
    CHECK(!m.active() && !strcmp(m.banner(60200),"Call ended"));
    // A call the phone starts by itself shows the same way.
    CallModel p;p.client(CallStateConnecting,0,100);
    CHECK(p.phase()==CallPhase::Connecting && p.calls()==1);
    p.client(CallStateLive,0,200);CHECK(p.live());
    // States with no call change nothing.
    CallModel q;q.client(CallStateEnded,0,10);q.client(CallStateFailed,0,20);q.client(CallStateIdle,0,30);
    CHECK(!q.active() && !q.banner(30));
}
static void deadlines() {
    CallModel m;
    m.tap(0);
    CHECK(m.tick(CallAnswerMaxMs)==CallModel::Request::None);
    CHECK(m.tick(CallAnswerMaxMs+1)==CallModel::Request::End && !strcmp(m.banner(CallAnswerMaxMs+1),"No answer"));
    CHECK(m.last_end()==CallEnd::NoAnswer);
    // Every connecting restarts the 60 s backstop; live ends it.
    m.tap(100000);m.client(CallStateConnecting,0,100000);
    CHECK(m.tick(100000+CallConnectingMaxMs)==CallModel::Request::None);
    m.client(CallStateConnecting,0,150000);
    CHECK(m.tick(100000+CallConnectingMaxMs+1)==CallModel::Request::None);
    CHECK(m.tick(150000+CallConnectingMaxMs+1)==CallModel::Request::End);
    CHECK(!strcmp(m.banner(150000+CallConnectingMaxMs+1),"Couldn't start the call"));
    m.tap(300000);m.client(CallStateLive,0,300100);
    CHECK(m.tick(300100+10*CallConnectingMaxMs)==CallModel::Request::None && m.live());
    // The clock wraps (millis every 49.7 days): deadlines still count right.
    CallModel w;w.tap(0xfffff000u);
    CHECK(w.tick(0xfffff000u+CallAnswerMaxMs)==CallModel::Request::None);
    CHECK(w.tick(0xfffff000u+CallAnswerMaxMs+1)==CallModel::Request::End);
}
int main() {
    controls();phases();deadlines();
    printf("%s call logic: %d checks, %d failures\n",failures?"FAIL":"PASS",checks,failures);
    return failures?1:0;
}
