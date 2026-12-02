/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaInput.h"
#include "GigaDisplay.h"
#include "GigaPairing.h"
#include "GigaUiLogic.h"
#include "GigaCapture.h"
#include "voice/giga_voice.h"
#include "GigaGadget.h"
#include "GigaConfig.h"
#include <Arduino_GigaDisplayTouch.h>
static Arduino_GigaDisplayTouch detector;
static bool ready=false,held=false;
static uint32_t lastPoll=0;
static unsigned ioErrors=0;
static mg_giga::PttHold talk;
bool giga_input_begin() {ready=detector.begin();return ready;}
static void talk_edge(mg_giga::PttHold::Edge edge) {
    using Edge=mg_giga::PttHold::Edge;
    if(edge==Edge::Begin)giga_capture_hold(true);
    else if(edge==Edge::End)giga_capture_hold(false);
    else if(edge==Edge::Cancel)giga_capture_cancel();
}
static void cancel_talk() {talk_edge(talk.cancel());giga_display_ptt(false,0);}
void giga_input_poll(uint32_t now) {
    if(!ready)return;
    now=millis(); // previous I/O may have advanced the clock
    if((uint32_t)(now-lastPoll)<16)return;
    lastPoll=now;
    bool prompt=giga_pairing_pending();
    if(prompt) {
        if(talk.armed())cancel_talk(); // an existing hold can never confirm a new prompt
        giga_display_caption_cancel();
    }
    Wire1.beginTransmission(GT911_I2C_ADDR_BA_BB);Wire1.write((uint8_t)0x81);Wire1.write((uint8_t)0x4e);
    if(Wire1.endTransmission()!=0 || Wire1.requestFrom((uint8_t)GT911_I2C_ADDR_BA_BB,(uint8_t)1)!=1) {
        if(++ioErrors>=3) {cancel_talk();giga_display_caption_cancel();held=true;}
        return;
    }
    uint8_t status=Wire1.read();
    if(!(status&0x80)) {
        if(!held)ioErrors=0; // isolated idle errors cannot swallow the next independent tap
        giga_display_caption_tick(now);
        // No update is not a fresh contact. After a read error, wait for a
        // valid point/release before completing the talk arming delay.
        if(!ioErrors)talk_edge(talk.tick(now));
        giga_display_ptt(talk.armed(),talk.fill(now));return;
    }
    if((status&15)>5) {ioErrors=0;cancel_talk();giga_display_caption_cancel();held=true;return;}
    GDTpoint_t points[5];uint8_t n=detector.getTouchPoints(points);
    // getTouchPoints also returns zero for a failed, short or not-ready
    // coordinate read. Contacts reported in our status snapshot make that
    // an I/O failure, never permission to release/re-arm the same finger.
    if(!n && (status&15)) {
        held=true; // consume even an initial contact whose coordinates could not be read
        if(++ioErrors>=3) {cancel_talk();giga_display_caption_cancel();}
        return;
    }
    ioErrors=0;
    if(!n) {
        talk_edge(talk.up());giga_display_caption_up();held=false;giga_display_ptt(false,0);return;
    }
    if(n!=1 || points[0].x>=480 || points[0].y>=800) {cancel_talk();giga_display_caption_cancel();held=true;return;}
    int x=points[0].y,y=479-points[0].x;
    if(held && talk.armed() && !mg_giga::talk_hit(x,y))cancel_talk(); // sliding away cancels, not sends
    if(held)giga_display_caption_move(x,y,now); // a contact never changes its original action
    if(!held) {
        using mg_giga::UiAction;
        bool callDisabled=!giga_gadget_enabled() || giga_config_unknown() || !giga_config_provisioned();
        switch(mg_giga::ui_action(x,y,prompt,giga_display_has_caption(),giga_display_pair_disabled(),callDisabled)) {
        case UiAction::Confirm:giga_pairing_confirm_touch();break;
        case UiAction::Call:
            // A call starts (pending until the phone answers) or ends; a
            // voice note being recorded or sent is not part of it.
            if(!giga_gadget_call().active()) {cancel_talk();giga_capture_cancel();giga_voice_cancel();}
            giga_gadget_call_tap(now);giga_display_call_changed();break;
        case UiAction::Happy:if(!giga_gadget_call().active())giga_display_happy();break;
        case UiAction::Talk: {
            // Phase only: lock-free, no 2.4 KB view copy on this stack.
            using Phase=giga::voice::Phase;
            const Phase phase=giga_voice_phase();
            if(!giga_gadget_call_route() &&
               (phase==Phase::Talking || phase==Phase::Sending || phase==Phase::Waiting || phase==Phase::Replying)) {
                // A tap on a busy turn abandons it explicitly (the capture's own
                // cancel no longer clears voice); continuing the hold starts a new turn.
                giga_capture_cancel();giga_voice_cancel();
            }
            talk.down(now);break;
        }
        case UiAction::Caption:giga_display_caption_down(x,y,now);break;
        case UiAction::Pair:
            giga_capture_cancel();giga_voice_cancel(); // pairing abandons any turn and its text
            (void)giga_pairing_request_discovery(now);
            giga_display_pair_instructions();break;
        case UiAction::None:break;
        }
    }
    held=true;
    talk_edge(talk.tick(now));giga_display_ptt(talk.armed(),talk.fill(now));
}
