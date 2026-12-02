/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaAudioUiLogic.h"
#include "GigaUiLogic.h"
#include "audio/giga_capture_logic.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <array>
#include <string>
int main() {
    using namespace mg_giga;
    unsigned checks=0;
    #define CHECK(x) do {assert(x);++checks;} while(0)
    CHECK(talk_hit(TalkX,TalkY));CHECK(talk_hit(TalkX+TalkRadius,TalkY));
    CHECK(!talk_hit(TalkX+TalkRadius+1,TalkY));CHECK(!talk_hit(INT_MIN,INT_MAX));
    CHECK(ui_action(TalkX,TalkY,false)==UiAction::Talk);
    CHECK(ui_action(TalkX,TalkY,true)==UiAction::None);
    CHECK(ui_action(400,460,false,true)==UiAction::Caption);
    CHECK(ui_action(400,460,true,true)==UiAction::None);
    CHECK(ui_action(720,190,false,true)==UiAction::Pair);
    CHECK(ui_action(720,80,false,true)==UiAction::Call);
    PttHold hold;using Edge=PttHold::Edge;
    hold.down(100);CHECK(hold.tick(349)==Edge::None);CHECK(hold.fill(225)==0.5f);
    CHECK(hold.tick(350)==Edge::Begin);CHECK(hold.tick(351)==Edge::None);
    CHECK(hold.up()==Edge::End);CHECK(!hold.armed());CHECK(hold.up()==Edge::None);
    hold.down(1000);CHECK(hold.up()==Edge::None); // a tap never opens or clears a voice turn
    hold.down(2000);CHECK(hold.tick(2250)==Edge::Begin);CHECK(hold.cancel()==Edge::Cancel);
    CHECK(hold.tick(5000)==Edge::None);
    hold.down(UINT32_MAX-100u);CHECK(hold.tick(149)==Edge::Begin);CHECK(hold.up()==Edge::End);
    FpsWindow fps;fps.reset(100);fps.frame(350);fps.frame(600);fps.frame(850);fps.frame(1100);
    CHECK(fabsf(fps.value(1100)-4.0f)<0.0001f);CHECK(fps.value(2601)==0.0f);
    fps.reset(UINT32_MAX-500u);fps.frame(UINT32_MAX-250u);fps.frame(UINT32_MAX);fps.frame(249);fps.frame(499);
    CHECK(fabsf(fps.value(499)-4.0f)<0.0001f);
    CHECK(blend565(0x1234,0xffff,0)==0x1234);CHECK(blend565(0x1234,0xabcd,255)==0xabcd);
    CHECK(blend565(0,0xffff,128)==0x8410);
    char text[256];caption_ascii("Hello \xe2\x80\x94 \xe2\x80\x9cMuse\xe2\x80\x9d\xf0\x9f\x91\x8b",text,sizeof(text));
    CHECK(!strcmp(text,"Hello - \"Muse\"?"));
    caption_ascii("\xff\xc2x\xe2\x82",text,sizeof(text));CHECK(strlen(text)==4);
    caption_ascii("a\xc1\x8a" "b\xe0\x80\x8a" "c\x7f" "d",text,sizeof(text));
    CHECK(!strchr(text,'\n'));CHECK(!strchr(text,127));
    CHECK(!strchr(text,10));
    // Use a stable buffer for the line iterator.
    std::string exactText=std::string("a ")+std::string(36,'b')+" next";
    CaptionLines exactLines(exactText.c_str());char exactLine[CaptionLines::Cols+1];
    CHECK(exactLines.next(exactLine) && strlen(exactLine)==38);
    char tiny[1]={'x'};caption_ascii("hello",tiny,sizeof(tiny));CHECK(tiny[0]==0);
    CHECK(CaptionLines::pages("")==0);CHECK(CaptionLines::pages("One line")==1);
    std::string longText(2000,'x');CHECK(CaptionLines::pages(longText.c_str())==14);
    CaptionLines lines("One two three\nNext line");char line[CaptionLines::Cols+1];
    CHECK(lines.next(line) && !strcmp(line,"One two three"));CHECK(lines.next(line) && !strcmp(line,"Next line"));
    CHECK(!lines.next(line));
    for(unsigned n=0;n<2200;++n) {
        std::string input(n,'a');CaptionLines iter(input.c_str());size_t kept=0;
        while(iter.next(line)) {CHECK(strlen(line)<=CaptionLines::Cols);kept+=strlen(line);}
        CHECK(kept==n);
    }
    using namespace mg_giga::audio;
    Pcm16 dsp;std::array<uint16_t,Block> raw{};std::array<int16_t,Block> pcm{};
    raw.fill(32768);auto m=dsp.process(raw.data(),pcm.data(),Block);
    CHECK(m.biasOk && !m.signalOk && m.level==0);for(auto p:pcm)CHECK(p==0);
    raw.fill(0);dsp.reset();m=dsp.process(raw.data(),pcm.data(),Block);CHECK(!m.biasOk && !m.signalOk);
    raw.fill(65535);dsp.reset();m=dsp.process(raw.data(),pcm.data(),Block);CHECK(!m.biasOk && !m.signalOk);
    dsp.reset();
    for(size_t i=0;i<Block;++i)raw[i]=(uint16_t)(32768+6000*sin(i*6.283185307179586*1000/Rate));
    for(unsigned i=0;i<6;++i)m=dsp.process(raw.data(),pcm.data(),Block);
    CHECK(m.biasOk && m.signalOk && m.level>0.5f && m.peak>0.15f);
    uint64_t energy=0;for(auto p:pcm)energy+=(uint64_t)((int64_t)p*p);CHECK(energy>1000000);
    for(unsigned trial=0;trial<2000;++trial) {
        for(size_t i=0;i<Block;++i)raw[i]=(uint16_t)((trial*173+i*997)&65535);
        m=dsp.process(raw.data(),pcm.data(),Block);
        CHECK(isfinite(m.level) && m.level>=0 && m.level<=1);CHECK(isfinite(m.bias) && m.bias>=0 && m.bias<=1);
    }
    wipe(pcm.data(),pcm.size()*sizeof(int16_t));for(auto p:pcm)CHECK(p==0);
    printf("PASS: %u checks — real-touch hold/cancel, FPS/window wrap, grey alpha, captions, A7 PCM/DC/bias/level\n",checks);
}
