/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
namespace mg_giga {
// The grey HOLD TO TALK circle, the lowest control in the right-hand column
// (below CALL and PAIR, GigaUiLogic.h); its label sits under it.
constexpr int TalkX=720,TalkY=334,TalkRadius=56;
inline bool talk_hit(int x,int y) {
    if(x<0 || x>=800 || y<0 || y>=480)return false;
    int dx=x-TalkX,dy=y-TalkY;
    return dx*dx+dy*dy<=TalkRadius*TalkRadius;
}
class PttHold {
public:
    enum class Edge {None,Begin,End,Cancel};
    static constexpr uint32_t HoldMs=250;
    void down(uint32_t now) {armed_=true;active_=false;began_=now;}
    Edge tick(uint32_t now) {
        if(armed_ && !active_ && (uint32_t)(now-began_)>=HoldMs) {active_=true;return Edge::Begin;}
        return Edge::None;
    }
    Edge up() {bool active=active_;armed_=active_=false;return active?Edge::End:Edge::None;}
    Edge cancel() {bool active=active_;armed_=active_=false;return active?Edge::Cancel:Edge::None;}
    bool armed() const {return armed_;}
    float fill(uint32_t now) const {
        if(!armed_)return 0;
        uint32_t age=now-began_;return age>=HoldMs?1.0f:(float)age/(float)HoldMs;
    }
private:
    bool armed_=false,active_=false;uint32_t began_=0;
};
class FpsWindow {
public:
    void reset(uint32_t now) {start_=last_=now;frames_=0;fps_=0;}
    void frame(uint32_t now) {
        last_=now;++frames_;uint32_t span=now-start_;
        if(span>=1000) {fps_=(float)frames_*1000.0f/(float)span;frames_=0;start_=now;}
    }
    float value(uint32_t now) const {return (uint32_t)(now-last_)>1500u?0.0f:fps_;}
private:
    uint32_t start_=0,last_=0,frames_=0;float fps_=0;
};
inline uint16_t blend565(uint16_t under,uint16_t over,uint8_t alpha) {
    unsigned inv=255u-alpha;
    unsigned r=(((under>>11)&31u)*inv+((over>>11)&31u)*alpha+127u)/255u;
    unsigned g=(((under>>5)&63u)*inv+((over>>5)&63u)*alpha+127u)/255u;
    unsigned b=((under&31u)*inv+(over&31u)*alpha+127u)/255u;
    return (uint16_t)((r<<11)|(g<<5)|b);
}
// The current GFX font is ASCII/CP437, not a UTF-8 font. Decode UTF-8 first,
// map common punctuation, and show one placeholder for an unsupported glyph
// rather than printing its encoded bytes. Server text remains unchanged.
inline void caption_ascii(const char *in,char *out,size_t cap) {
    if(!cap)return;
    size_t n=0;
    const unsigned char *p=reinterpret_cast<const unsigned char *>(in?in:"");
    while(*p && n+1<cap) {
        uint32_t cp=*p++;
        if(cp>=128) {
            unsigned need=0;uint32_t minimum=0;
            if(cp>=0xc2 && cp<=0xdf) {need=1;minimum=0x80;cp&=31;}
            else if(cp>=0xe0 && cp<=0xef) {need=2;minimum=0x800;cp&=15;}
            else if(cp>=0xf0 && cp<=0xf4) {need=3;minimum=0x10000;cp&=7;}
            else cp='?';
            bool valid=need!=0;
            for(unsigned i=0;i<need;++i) {
                if((*p&0xc0)!=0x80) {valid=false;break;}
                cp=(cp<<6)|(*p++&63);
            }
            if(!valid || cp<minimum || cp>0x10ffff || (cp>=0xd800 && cp<=0xdfff))cp='?';
        }
        char c=cp<128?(char)cp:'?';
        if(cp==0x2018 || cp==0x2019)c='\'';
        if(cp==0x201c || cp==0x201d)c='"';
        if(cp==0x2013 || cp==0x2014)c='-';
        if(cp==0xa0)c=' ';
        if(c=='\t' || c=='\r')c=' ';
        if(((unsigned char)c<32 && c!='\n') || c==127)continue;
        out[n++]=c;
    }
    out[n]=0;
}
class CaptionLines {
public:
    static constexpr size_t Cols=38,Rows=4;
    explicit CaptionLines(const char *s):text_(s?s:"") {}
    bool next(char out[Cols+1]) {
        if(!text_[at_]) {out[0]=0;return false;}
        while(text_[at_]==' ')++at_;
        if(!text_[at_]) {out[0]=0;return false;}
        size_t start=at_,n=0,lastSpace=Cols;
        while(text_[at_] && text_[at_]!='\n' && n<Cols) {
            char c=text_[at_++];out[n]=c;if(c==' ')lastSpace=n;++n;
        }
        if(n==Cols && text_[at_] && text_[at_]!=' ' && text_[at_]!='\n' && lastSpace>0 && lastSpace<Cols) {
            n=lastSpace;at_=start+lastSpace+1;
        } else if(text_[at_]=='\n')++at_;
        while(n && out[n-1]==' ')--n;
        out[n]=0;return true;
    }
    static size_t count(const char *text) {
        CaptionLines it(text);char line[Cols+1];size_t n=0;while(it.next(line))++n;
        return n;
    }
    static size_t pages(const char *text) {
        size_t n=count(text);
        return n?(n+Rows-1)/Rows:0;
    }
private:
    const char *text_;size_t at_=0;
};
}
