/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaCaptionLogic.h"
#include "GigaUiLogic.h"
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
static unsigned checks=0,failures=0;
#define CHECK(x) do {++checks;if(!(x)){++failures;std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);}} while(0)
using Scroll=mg_giga::CaptionScroll;
int main() {
    Scroll s;
    CHECK(!s.scrollable() && s.following() && !s.dragging());
    for(size_t n=0;n<=4;++n) {
        s.update(1,1,n);CHECK(s.total()==n && s.first()==0 && !s.bar().visible);
        CHECK(!s.down(400,430,100));
    }
    s.update(1,1,20);CHECK(s.first()==16 && s.max_first()==16);
    auto b=s.bar();CHECK(b.visible && b.height>=14 && b.y+b.height==Scroll::TrackY+Scroll::TrackHeight);
    CHECK(s.down(400,420,100));s.move(400,441,116);s.up();
    CHECK(s.first()==15 && !s.following() && !s.dragging()); // finger down reads older text
    s.update(1,1,24);CHECK(s.first()==15 && !s.following()); // stream cannot steal the reading position
    CHECK(s.down(400,455,200));s.move(400,371,216);s.up();CHECK(s.first()==19);
    CHECK(s.down(400,455,240));s.move(400,371,256);s.up();CHECK(s.first()==20 && s.following());
    s.update(1,1,30);CHECK(s.first()==26); // bottom resumes following the live reply
    // A harmless tap pauses only until release; new streaming lines are then followed.
    CHECK(s.down(400,430,300));s.update(1,1,32);CHECK(s.first()==26);
    s.up();CHECK(s.first()==28 && s.following());
    // Small finger noise is not a scroll.
    uint32_t changed=s.changes();CHECK(s.down(400,430,350));s.move(403,432,366);s.up();
    CHECK(s.changes()==changed && s.following());
    CHECK(s.down(400,430,370));s.move(400,441,386);s.up();
    CHECK(s.changes()==changed && s.following()); // 11 px tap jitter stays inside the slop
    // Track click and thumb drag can reach both ends exactly.
    CHECK(s.down(634,388,400));CHECK(s.first()==0);s.up();CHECK(!s.following());
    b=s.bar();CHECK(b.y==Scroll::TrackY);
    CHECK(s.down(633,b.y+3,450));s.move(633,479,466);s.up();CHECK(s.first()==s.max_first() && s.following());
    CHECK(s.down(633,470,500));s.move(633,366,516);s.up();CHECK(s.first()==0 && !s.following());
    // The thumb may shrink while more response text streams in.
    s.update(1,1,5);CHECK(s.down(634,470,520));s.update(1,1,100);
    s.move(634,479,536);s.up();CHECK(s.first()==96 && s.following());
    CHECK(s.down(634,460,550));s.update(1,1,8);s.move(634,366,566);s.up();
    CHECK(s.first()==0 && !s.following());
    // A thumb remains grabbed across a small sideways finger drift.
    CHECK(s.down(633,390,570));s.move(644,450,586);CHECK(s.dragging());
    s.move(644,479,590);s.up();CHECK(s.first()==s.max_first() && s.following());
    // Leaving the text rectangle cancels; it does not transfer to the mic or Pair.
    CHECK(s.down(400,430,600));s.move(mg_giga::TalkX,mg_giga::TalkY,616);CHECK(!s.dragging());
    CHECK(!s.down(mg_giga::TalkX,mg_giga::TalkY,650));CHECK(!s.down(720,190,650));
    CHECK(mg_giga::ui_action(mg_giga::TalkX,mg_giga::TalkY,false,true)==mg_giga::UiAction::Talk);
    CHECK(mg_giga::ui_action(634,420,false,true)==mg_giga::UiAction::Caption);
    CHECK(mg_giga::ui_action(400,420,true,true)==mg_giga::UiAction::None);
    CHECK(!Scroll::hit(640,420) && Scroll::hit(639,479) && !Scroll::hit(160,480));
    CHECK(!Scroll::hit(std::numeric_limits<int>::min(),std::numeric_limits<int>::max()));
    // The gesture uses only fresh touch frames, including across timestamp wrap.
    CHECK(s.down(400,430,0xffffff80u));s.tick(0x00000079u);CHECK(s.dragging());
    s.tick(0x0000007bu);CHECK(!s.dragging());
    CHECK(s.down(400,430,1000));s.update(2,1,30);CHECK(!s.dragging() && s.following() && s.first()==26);
    CHECK(s.down(400,430,1100));s.move(400,451,1116);s.up();CHECK(!s.following());
    s.update(2,2,1);CHECK(s.first()==0 && s.following()); // heard/reply/error replacement
    s.update(2,1,50);CHECK(s.first()==46);s.update(2,0,0);CHECK(!s.bar().visible && s.first()==0);
    // All wrapping is reachable: words, hard wraps, blank lines and long responses.
    using mg_giga::CaptionLines;
    CHECK(CaptionLines::count("")==0 && CaptionLines::count("One\nTwo\n\nFour")==4);
    for(size_t bytes=1;bytes<=2047;++bytes) {
        std::string text(bytes,'x');size_t rows=(bytes+37)/38;
        CHECK(CaptionLines::count(text.c_str())==rows);
        s.update(3,1,rows);
        CaptionLines it(text.c_str());char line[CaptionLines::Cols+1];size_t consumed=0;
        while(it.next(line))consumed+=std::strlen(line);
        CHECK(consumed==bytes && s.first()<=s.max_first());
    }
    // Randomized drag/stream/replace cases keep every scrollbar pixel inside its viewport.
    uint32_t rng=1;
    for(unsigned i=0;i<50000;++i) {
        rng=rng*1664525u+1013904223u;size_t rows=(rng>>12)%2200u;
        s.update(i/50,static_cast<uint8_t>((rng>>24)%3u),rows);
        int x=160+static_cast<int>((rng>>8)%480u),y=366+static_cast<int>(rng%114u);
        if(s.down(x,y,i*20u)) {
            rng=rng*1664525u+1013904223u;
            s.move(x,366+static_cast<int>(rng%114u),i*20u+16u);
            if(i%3==0)s.update(i/50,static_cast<uint8_t>((rng>>24)%3u),(rng>>12)%2200u);
            s.up();
        }
        CHECK(s.first()<=s.max_first());b=s.bar();
        CHECK(b.y>=Scroll::TrackY && b.height>=Scroll::MinThumb && b.y+b.height<=Scroll::TrackY+Scroll::TrackHeight);
        if(s.following())CHECK(s.first()==s.max_first());
    }
    s.update(999,1,std::numeric_limits<size_t>::max());CHECK(s.total()==65535 && s.first()==65531);
    std::printf("caption scroll: %u checks, %u failures; state %zu bytes\n",checks,failures,sizeof(Scroll));
    return failures?1:0;
}
