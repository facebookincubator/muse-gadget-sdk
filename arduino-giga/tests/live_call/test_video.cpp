/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The call picture's path on the host: the SDK's own H.264 vectors
// (esp32/tests/vectors/h264) through muse_vdec and tinyh264 built as the
// firmware builds them (TINYH264_CUSTOM_ALLOC), then GigaVideoBlit's two
// passes, checked pixel for pixel against a direct per-pixel reference of the
// landscape canvas; and the panel helpers against GFX's own rotation.
#include "GigaVideoBlit.h"
#include "GigaAudioUiLogic.h"
extern "C" {
#include "muse_vdec.h"
#include "muse_vstream.h"
}
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <string>
static int failures=0,checks=0;
#define CHECK(c) do {++checks;if(!(c)) {++failures;printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#c);}} while(0)
static size_t liveBlocks=0;
extern "C" void *tinyh264_alloc(size_t n) {++liveBlocks;return malloc(n?n:1);}
extern "C" void *tinyh264_alloc_hot(size_t n) {++liveBlocks;return malloc(n?n:1);}
extern "C" void tinyh264_free(void *p) {if(p) {--liveBlocks;free(p);}}
using namespace mg_giga::video;
// GFX rotation 1, as GigaDisplay_GFX::drawPixel maps it: landscape (x, y) to
// native (479 - y, x), 480 a native row.
static size_t native(int lx,int ly) {return static_cast<size_t>(lx)*PanelW+static_cast<size_t>(PanelW-1-ly);}
static std::vector<uint8_t> load(const std::string &path) {
    std::vector<uint8_t> d;FILE *f=fopen(path.c_str(),"rb");if(!f)return d;
    uint8_t b[65536];size_t n;while((n=fread(b,1,sizeof(b),f))>0)d.insert(d.end(),b,b+n);
    fclose(f);return d;
}
// Annex B to access units: a new one at an AUD, a parameter set or SEI after
// a slice, or a slice whose first_mb_in_slice is 0 after a slice.
static std::vector<std::vector<uint8_t>> access_units(const std::vector<uint8_t> &s) {
    std::vector<size_t> starts;
    for(size_t i=0;i+3<s.size();++i)if(s[i]==0 && s[i+1]==0 && s[i+2]==1) {starts.push_back(i>0 && s[i-1]==0?i-1:i);i+=2;}
    std::vector<std::vector<uint8_t>> aus;std::vector<uint8_t> cur;bool slice=false;
    for(size_t k=0;k<starts.size();++k) {
        size_t a=starts[k],b=k+1<starts.size()?starts[k+1]:s.size();
        size_t h=a;while(s[h]==0)++h;++h;   // past the start code
        if(h>=b)continue;
        int type=s[h]&31;
        bool first=(type==1 || type==5) && h+1<b && (s[h+1]&0x80);
        if(slice && (type==9 || type==7 || type==8 || type==6 || first)) {aus.push_back(cur);cur.clear();slice=false;}
        cur.insert(cur.end(),s.begin()+a,s.begin()+b);
        if(type==1 || type==5)slice=true;
    }
    if(!cur.empty())aus.push_back(cur);
    return aus;
}
static int decode_and_check(const std::string &path,int expectW,int expectH) {
    std::vector<uint8_t> s=load(path);
    if(s.empty()) {printf("FAIL missing vector %s\n",path.c_str());++failures;return 0;}
    auto aus=access_units(s);
    muse_vdec_t *d=muse_vdec_open(MUSE_VIDEO_CODEC_H264,expectW,expectH);
    CHECK(d!=nullptr);if(!d)return 0;
    static std::vector<uint16_t> t(240*240),fb(PanelW*PanelH),map(PanelW);
    int pictures=0,checked=0;
    for(auto &au:aus) {
        muse_pic_t pic;
        muse_vdec_result_t r=muse_vdec_decode(d,au.data(),static_cast<uint32_t>(au.size()),&pic);
        CHECK(r!=MUSE_VDEC_ERROR);
        if(r!=MUSE_VDEC_PICTURE)continue;
        ++pictures;
        CHECK(pic.w==expectW && pic.h==expectH);
        if(pic.w>240 || pic.h>240)continue;
        yuv420_to_rgb565_t(pic.y,pic.u,pic.v,pic.y_stride,pic.c_stride,pic.w,pic.h,t.data());
        for(auto &p:fb)p=0xabcd;   // guard: everything outside the canvas must stay
        blit_canvas(t.data(),pic.w,pic.h,fb.data(),0x0000,map.data());
        bool ok=true;
        for(int ly=0;ly<Canvas && ok;++ly)for(int lx=0;lx<Canvas;++lx) {
            uint16_t want=canvas_reference(pic.y,pic.u,pic.v,pic.y_stride,pic.c_stride,pic.w,pic.h,lx,ly,0x0000);
            if(fb[native(CanvasLeft+lx,ly)]!=want) {ok=false;printf("pixel %d,%d frame %d: %04x want %04x\n",lx,ly,pictures,fb[native(CanvasLeft+lx,ly)],want);break;}
        }
        CHECK(ok);
        for(int lx=0;lx<PanelH;++lx) {
            if(lx>=CanvasLeft && lx<CanvasLeft+Canvas)continue;
            for(int ly=0;ly<PanelW;++ly)if(fb[native(lx,ly)]!=0xabcd) {ok=false;break;}
        }
        CHECK(ok);   // the canvas only
        ++checked;
    }
    muse_vdec_close(d);
    printf("  %s: %zu access units, %d pictures %dx%d, %d checked\n",path.substr(path.rfind('/')+1).c_str(),aus.size(),pictures,expectW,expectH,checked);
    return pictures;
}
static void geometry() {
    Fit f=fit(240,240);CHECK(f.dw==480 && f.dh==480 && f.ox==0 && f.oy==0);
    f=fit(208,208);CHECK(f.dw==480 && f.dh==480);
    f=fit(240,180);CHECK(f.dw==480 && f.dh==360 && f.ox==0 && f.oy==60);
    f=fit(112,160);CHECK(f.dh==480 && f.dw==336 && f.ox==72);
    f=fit(0,10);CHECK(f.dw==0);
    // Colours: BT.601 limited range, the SDK's Q12 constants.
    CHECK(yuv_pixel(16,128,128)==0x0000);
    CHECK(yuv_pixel(235,128,128)==0xffff);
    CHECK((yuv_pixel(81,90,240)>>11)>=30);    // red
    CHECK(((yuv_pixel(145,54,34)>>5)&63)>=60); // green
    // darken = blend565(pixel, black, alpha) exactly; put_strip = drawPixel's mapping.
    std::vector<uint16_t> fb(PanelW*PanelH);
    for(size_t i=0;i<fb.size();++i)fb[i]=static_cast<uint16_t>(i*2654435761u>>16);
    std::vector<uint16_t> ref=fb;
    darken(fb.data(),160,366,640,480,216);
    bool ok=true;
    for(int lx=0;lx<PanelH;++lx)for(int ly=0;ly<PanelW;++ly) {
        uint16_t want=lx>=160 && lx<640 && ly>=366?mg_giga::blend565(ref[native(lx,ly)],0x0000,216):ref[native(lx,ly)];
        if(fb[native(lx,ly)]!=want)ok=false;
    }
    CHECK(ok);
    std::vector<uint16_t> strip(480*16);
    for(size_t i=0;i<strip.size();++i)strip[i]=static_cast<uint16_t>(i*40503u);
    put_strip(fb.data(),strip.data(),480,160,32,16);
    ok=true;
    for(int r=0;r<16;++r)for(int x=0;x<480;++x)if(fb[native(160+x,32+r)]!=strip[static_cast<size_t>(r)*480+x])ok=false;
    CHECK(ok);
}
static void ring() {
    // The protocol's ring and frame reader as the call uses them: a frame
    // written in pieces comes out whole; a lost piece flags the next frame.
    static uint8_t buf[65536];muse_vstream_t v;muse_vstream_init(&v,buf,sizeof(buf),sizeof(buf)/2);
    v.codec=0;muse_vstream_start(&v);
    uint8_t au[]={0,0,0,1,0x65,0x88,0x84,0x21,0xa0};
    uint8_t hdr[8]={MUSE_VIDEO_FRAME_MAGIC,MUSE_VIDEO_FRAME_KEY,7,0,sizeof(au),0,0,0};
    muse_vstream_write(&v,hdr,3);muse_vstream_write(&v,hdr+3,5);muse_vstream_write(&v,au,4);
    uint8_t out[64];muse_vframe_t f;
    CHECK(muse_vstream_pop(&v,out,sizeof(out),&f)==0);   // not whole yet
    muse_vstream_write(&v,au+4,sizeof(au)-4);
    CHECK(muse_vstream_pop(&v,out,sizeof(out),&f)==static_cast<int32_t>(sizeof(au)) && f.number==7 && (f.flags&MUSE_VIDEO_FRAME_KEY) && !f.after_gap);
    CHECK(!memcmp(out,au,sizeof(au)));
}
int main(int argc,char **argv) {
    std::string dir=argc>1?argv[1]:"esp32/tests/vectors/h264";
    geometry();ring();
    int n=0;
    n+=decode_and_check(dir+"/testsrc2_208.264",208,208);
    n+=decode_and_check(dir+"/vt_112_crop.264",112,112);
    n+=decode_and_check(dir+"/vt_80_crop.264",80,80);
    CHECK(n>10);
    CHECK(liveBlocks==0);   // every decoder block went back through tinyh264_free
    printf("%s video blit: %d checks, %d failures\n",failures?"FAIL":"PASS",checks,failures);
    return failures?1:0;
}
