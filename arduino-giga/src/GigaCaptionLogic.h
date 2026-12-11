/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include "GigaAudioUiLogic.h"
#include <stddef.h>
#include <stdint.h>

namespace mg_giga {
// Main/display-thread caption viewport. Fixed state, no text copy/allocation.
// A gesture is owned from its initial contact until release/cancel: crossing
// the microphone or Pair controls must never transfer it to another action.
class CaptionScroll {
public:
    static constexpr int Left=160,Right=640,Top=366,Bottom=480;
    static constexpr int LineHeight=21,VisibleRows=4;
    static constexpr int TrackX=630,TrackY=388,TrackHeight=84,TrackWidth=8;
    static constexpr int BarHitX=624,MinThumb=14,DragSlop=12,BarDrift=24;
    static constexpr uint32_t TouchTimeoutMs=250;
    struct Bar {bool visible;int y,height;};

    static bool hit(int x,int y) {
        return x>=Left && x<Right && y>=Top && y<Bottom;
    }
    void update(uint32_t turn,uint8_t kind,size_t lines) {
        if(turn!=turn_ || kind!=kind_ || lines==0) {
            turn_=turn;kind_=kind;first_=0;follow_=true;gesture_=Gesture::None;
        }
        total_=static_cast<uint16_t>(lines>65535u?65535u:lines);
        if(first_>max_first())first_=max_first();
        if(follow_ && !dragging())first_=max_first();
        if(!scrollable()) {first_=0;follow_=true;gesture_=Gesture::None;}
    }
    bool down(int x,int y,uint32_t now) {
        if(!hit(x,y) || !scrollable())return false;
        beforeFollow_=follow_;follow_=false;moved_=false;
        startY_=y;startFirst_=first_;lastTouch_=now;++gestures_;
        if(x>=BarHitX) {
            gesture_=Gesture::Bar;
            Bar b=bar();
            if(y>=b.y && y<b.y+b.height)grab_=y-b.y;
            else {grab_=b.height/2;moved_=true;move_bar(y);}
        } else gesture_=Gesture::Text;
        return true;
    }
    void move(int x,int y,uint32_t now) {
        if(!dragging())return;
        bool inside=gesture_==Gesture::Bar?
            x>=Left && x<Right+BarDrift && y>=Top-BarDrift && y<Bottom+BarDrift:hit(x,y);
        if(!inside) {cancel();return;}
        lastTouch_=now;
        if(gesture_==Gesture::Bar) {moved_=true;move_bar(y);return;}
        int dy=startY_-y;
        if(dy<DragSlop && dy>-DragSlop && !moved_)return;
        moved_=true;
        int rows=dy>=0?(dy+LineHeight/2)/LineHeight:-((-dy+LineHeight/2)/LineHeight);
        set_first(static_cast<int>(startFirst_)+rows);
    }
    void up() {finish();}
    void cancel() {finish();}
    void tick(uint32_t now) {
        if(dragging() && static_cast<uint32_t>(now-lastTouch_)>TouchTimeoutMs)cancel();
    }
    // Kept as a bounded programmatic page control, not a touch-down action.
    void next() {
        if(!scrollable())return;
        set_first(first_==max_first()?0:static_cast<int>(first_)+VisibleRows);
        follow_=first_==max_first();
    }
    uint16_t first() const {return first_;}
    uint16_t total() const {return total_;}
    uint16_t max_first() const {return total_>VisibleRows?static_cast<uint16_t>(total_-VisibleRows):0;}
    bool scrollable() const {return total_>VisibleRows;}
    bool following() const {return follow_;}
    bool dragging() const {return gesture_!=Gesture::None;}
    uint32_t gestures() const {return gestures_;}
    uint32_t changes() const {return changes_;}
    Bar bar() const {
        if(!scrollable())return {false,TrackY,TrackHeight};
        int height=TrackHeight*VisibleRows/static_cast<int>(total_);
        if(height<MinThumb)height=MinThumb;
        if(height>TrackHeight)height=TrackHeight;
        int travel=TrackHeight-height;
        int y=TrackY+(static_cast<int>(first_)*travel+max_first()/2)/max_first();
        return {true,y,height};
    }
private:
    enum class Gesture : uint8_t {None,Text,Bar};
    void set_first(int value) {
        if(value<0)value=0;
        if(value>max_first())value=max_first();
        if(first_!=value) {first_=static_cast<uint16_t>(value);++changes_;}
    }
    void move_bar(int y) {
        Bar b=bar();int travel=TrackHeight-b.height;
        if(travel<=0)return;
        // Streaming text can shrink the thumb during a held drag. Keep its
        // grab point inside the current thumb so both endpoints stay reachable.
        if(grab_>=b.height)grab_=b.height-1;
        int position=y-TrackY-grab_;
        if(position<0)position=0;
        if(position>travel)position=travel;
        set_first((position*max_first()+travel/2)/travel);
    }
    void finish() {
        if(!dragging())return;
        gesture_=Gesture::None;
        if(!moved_ && beforeFollow_) {follow_=true;first_=max_first();}
        else follow_=first_==max_first();
    }
    uint32_t turn_=0,lastTouch_=0,gestures_=0,changes_=0;
    uint16_t total_=0,first_=0,startFirst_=0;
    uint8_t kind_=0;
    Gesture gesture_=Gesture::None;
    bool follow_=true,beforeFollow_=true,moved_=false;
    int startY_=0,grab_=0;
};
static_assert(CaptionScroll::VisibleRows==CaptionLines::Rows,"caption viewport row count");
static_assert(170+static_cast<int>(CaptionLines::Cols-1)*12+10<=CaptionScroll::TrackX,
              "text glyphs must not overlap the scrollbar");
static_assert(sizeof(CaptionScroll)<=64,"fixed caption-scroll state");
}
