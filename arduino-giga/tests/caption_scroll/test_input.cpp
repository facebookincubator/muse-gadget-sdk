/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Real GigaInput.cpp against a synthetic GT911. No physical gesture/mic/network.
#include "GigaInput.h"
#include "GigaDisplay.h"
#include "GigaPairing.h"
#include "GigaCapture.h"
#include "GigaCaptionLogic.h"
#include "voice/giga_voice.h"
#include "GigaGadget.h"
#include "GigaConfig.h"
#include <Arduino_GigaDisplayTouch.h>
#include <cstdio>
static unsigned checks=0,failures=0;
#define CHECK(x) do {++checks;if(!(x)){++failures;std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);}} while(0)
static mg_giga::CaptionScroll scroll;
static bool prompt=false,captionVisible=true,pairBlocked=false;
static unsigned micStarts=0,micEnds=0,micCancels=0,voiceCancels=0,pairRequests=0,confirms=0,oldPages=0,callTaps=0;
static mg_giga::CallModel callModel;
const mg_giga::CallModel &giga_gadget_call() {return callModel;}
bool giga_gadget_enabled() {return true;}
void giga_gadget_call_tap(uint32_t now) {++callTaps;(void)callModel.tap(now);}
bool giga_gadget_call_route() {return callModel.live() || callModel.phase()==mg_giga::CallPhase::Connecting;}
void giga_display_call_changed() {}
bool giga_config_unknown() {return false;}
bool giga_config_provisioned() {return true;}
// The right-hand column's controls (GigaUiLogic.h): mic circle and Pair.
static constexpr int MicX=mg_giga::TalkX,MicY=mg_giga::TalkY,PairX=720,PairY=190,CallX=720,CallY=80;
bool giga_pairing_pending() {return prompt;}
void giga_pairing_confirm_touch() {++confirms;}
bool giga_pairing_request_discovery(uint32_t) {++pairRequests;return true;}
void giga_capture_hold(bool held) {if(held)++micStarts;else ++micEnds;}
void giga_capture_cancel() {++micCancels;}
void giga_voice_cancel() {++voiceCancels;}
giga::voice::Phase giga_voice_phase() {return giga::voice::Phase::Idle;}
void giga_display_mode(muse_mode_t,float) {}
void giga_display_happy() {}
void giga_display_pair_instructions() {}
void giga_display_ptt(bool,float) {}
bool giga_display_has_caption() {return captionVisible && !prompt && scroll.total()!=0;}
bool giga_display_pair_disabled() {return pairBlocked;}
void giga_display_caption_next() {++oldPages;}
void giga_display_caption_down(int x,int y,uint32_t now) {if(giga_display_has_caption())scroll.down(x,y,now);}
void giga_display_caption_move(int x,int y,uint32_t now) {if(giga_display_has_caption())scroll.move(x,y,now);else scroll.cancel();}
void giga_display_caption_up() {scroll.up();}
void giga_display_caption_cancel() {scroll.cancel();}
void giga_display_caption_tick(uint32_t now) {scroll.tick(now);}
static void frame(int x,int y,uint8_t count=1,bool fresh=true) {
    touch_test::now+=20;touch_test::count=count;touch_test::status=static_cast<uint8_t>((fresh?0x80u:0u)|count);
    touch_test::points[0]={static_cast<uint16_t>(479-y),static_cast<uint16_t>(x)};
    giga_input_poll(touch_test::now);
}
static void release() {frame(0,0,0);}
int main() {
    CHECK(giga_input_begin());scroll.update(1,1,20);release();
    frame(400,420);CHECK(scroll.dragging());frame(400,462);release();
    CHECK(scroll.first()==14 && !scroll.following());CHECK(micStarts==0 && voiceCancels==0 && oldPages==0);
    frame(634,388);CHECK(scroll.first()==0);frame(634,479);release();CHECK(scroll.first()==16 && scroll.following());
    // No transfer into the mic or Pair on a continuing text contact.
    frame(400,430);frame(MicX,MicY);for(int i=0;i<16;++i)frame(MicX,MicY);release();
    CHECK(!scroll.dragging() && micStarts==0 && voiceCancels==0);
    frame(400,430);frame(PairX,PairY);release();CHECK(pairRequests==0);
    // Multitouch ends the scroll and requires release before another action.
    frame(400,430);frame(400,451,2);CHECK(!scroll.dragging());
    for(int i=0;i<16;++i) {frame(MicX,MicY);}
    release();CHECK(micStarts==0 && pairRequests==0);
    // A pending pairing prompt never adopts the text contact as confirmation.
    frame(400,430);prompt=true;frame(400,240);release();CHECK(confirms==0 && !scroll.dragging());
    frame(400,240);release();CHECK(confirms==1);prompt=false;
    // Touch ready-bit absence is not release; a stale scroll is safely cancelled.
    frame(400,430);for(int i=0;i<14;++i)frame(400,430,1,false);CHECK(!scroll.dragging());
    frame(MicX,MicY);release();CHECK(micStarts==0);
    // Three I/O errors cancel the gesture without rearming it on recovery.
    frame(400,430);touch_test::ioError=true;for(int i=0;i<3;++i)frame(400,430);
    touch_test::ioError=false;frame(MicX,MicY);release();CHECK(!scroll.dragging() && micStarts==0);
    // Invalid coordinates and touch counts also consume the old contact.
    frame(400,430);touch_test::now+=20;touch_test::status=0x81;touch_test::count=1;
    touch_test::points[0]={480,800};giga_input_poll(touch_test::now);frame(MicX,MicY);release();CHECK(micStarts==0);
    frame(400,430);frame(400,430,6);frame(MicX,MicY);release();CHECK(micStarts==0);
    // New reply content resets an in-flight scroll, never changing contact ownership.
    frame(400,430);scroll.update(2,1,30);frame(MicX,MicY);release();CHECK(micStarts==0 && scroll.following());
    // The next independent mic hold still works as before; text gestures don't disable audio.
    frame(MicX,MicY);for(int i=0;i<14;++i)frame(MicX,MicY);CHECK(micStarts==1);release();CHECK(micEnds==1);
    frame(MicX,MicY);for(int i=0;i<14;++i)frame(MicX,MicY);
    unsigned before=micCancels;frame(400,430);release();CHECK(micStarts==2 && micEnds==1 && micCancels==before+1);
    // A separate Pair press retains its explicit voice cancellation, without a scroll.
    frame(PairX,PairY);release();CHECK(pairRequests==1 && voiceCancels==1);
    // CALL: a tap asks for a call and a second ends it; a text contact that
    // slides onto it never presses it; it cancels a voice note in progress.
    frame(400,430);frame(CallX,CallY);release();CHECK(callTaps==0);
    unsigned vc=voiceCancels;frame(CallX,CallY);release();
    CHECK(callTaps==1 && callModel.phase()==mg_giga::CallPhase::Asked && voiceCancels==vc+1);
    frame(CallX,CallY);release();CHECK(callTaps==2 && !callModel.active());
    // A zero-point coordinate failure with a positive status count is NOT release.
    unsigned starts=micStarts,ends=micEnds;
    frame(400,430);touch_test::coordinateError=true;frame(400,430);
    touch_test::coordinateError=false;
    for(int i=0;i<16;++i) {frame(MicX,MicY);}
    release();CHECK(micStarts==starts && micEnds==ends);
    frame(400,430);prompt=true;touch_test::coordinateError=true;frame(400,430);
    touch_test::coordinateError=false;frame(400,240);release();prompt=false;
    CHECK(confirms==1); // the same finger cannot confirm through a failed read
    frame(MicX,MicY);for(int i=0;i<14;++i) {frame(MicX,MicY);}
    ends=micEnds;before=micCancels;
    touch_test::coordinateError=true;frame(MicX,MicY);CHECK(micEnds==ends);
    frame(MicX,MicY);frame(MicX,MicY);CHECK(micEnds==ends && micCancels==before+1);
    touch_test::coordinateError=false;release();CHECK(micEnds==ends);
    // Failed initial coordinates consume the whole contact, too.
    starts=micStarts;touch_test::coordinateError=true;frame(400,430);
    touch_test::coordinateError=false;
    for(int i=0;i<16;++i) {frame(MicX,MicY);}
    release();CHECK(micStarts==starts);
    // Not-ready status frames between coordinate failures don't reset the error count.
    starts=micStarts;frame(MicX,MicY);touch_test::coordinateError=true;frame(MicX,MicY);
    for(int i=0;i<16;++i) {frame(MicX,MicY,1,false);}
    CHECK(micStarts==starts); // an uncertain touch cannot finish arming the mic
    frame(MicX,MicY);frame(MicX,MicY,1,false);frame(MicX,MicY);
    touch_test::coordinateError=false;release();CHECK(micStarts==starts);
    // Isolated status-read errors while idle must not swallow the next fresh tap.
    starts=micStarts;
    for(int i=0;i<3;++i) {
        touch_test::ioError=true;frame(0,0,0);
        touch_test::ioError=false;frame(0,0,0,false);
    }
    frame(MicX,MicY);for(int i=0;i<14;++i) {frame(MicX,MicY);}
    release();CHECK(micStarts==starts+1);
    // A connected PAIRED indicator is inert: no cancellation, discovery or overlay.
    pairBlocked=true;unsigned cancelsBefore=micCancels,voiceBefore=voiceCancels;
    frame(PairX,PairY);release();
    CHECK(pairRequests==1 && voiceCancels==voiceBefore && micCancels==cancelsBefore);
    frame(PairX,PairY);pairBlocked=false;frame(PairX,PairY);release();
    CHECK(pairRequests==1); // a disabled contact is still consumed until release
    frame(PairX,PairY);release();CHECK(pairRequests==2 && voiceCancels==voiceBefore+1);
    pairBlocked=true;prompt=true;frame(400,240);release();prompt=false;
    CHECK(confirms==2); // an independently armed secure prompt is not blocked by the label
    pairBlocked=false;
    CHECK(oldPages==0);
    std::printf("caption input isolation: %u checks, %u failures\n",checks,failures);
    return failures?1:0;
}
