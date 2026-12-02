/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// A call's decoded pictures onto the GIGA Display Shield, in two passes that
// keep both memories streaming:
//   1. yuv420_to_rgb565_t (the video worker): BT.601 limited-range I420 to
//      RGB565, written transposed (t[x * h + y]) into tightly coupled RAM;
//      source rows are read in order.
//   2. blit_canvas (the display thread): the transposed picture, scaled to fit
//      the 480 x 480 avatar canvas, into the panel buffer in its native
//      portrait order. The panel is 480 x 800 portrait and the UI runs it
//      landscape (GFX rotation 1: landscape (x, y) is native (479 - y, x)), so
//      a landscape column is a native row: every native row of the canvas is
//      one contiguous write, a source column read in order.
// The arithmetic matches the SDK's video path (esp32/components/muse/muse_yuv.c,
// BT.601 limited range in Q12). Plain C++, no Arduino: host tests check it
// against a direct per-pixel reference.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
namespace mg_giga {
namespace video {
inline constexpr int PanelW=480;      // native row length (pixels)
inline constexpr int PanelH=800;      // native rows
inline constexpr int CanvasLeft=160;  // the canvas: landscape x 160..639, all of y
inline constexpr int Canvas=480;
inline constexpr int Q12Y=4769,Q12RV=6537,Q12GU=1604,Q12GV=3330,Q12BU=8263;
inline int clamp8(int x) {return x<0?0:x>255?255:x;}
inline uint16_t pack565(int r,int g,int b) {
    return static_cast<uint16_t>(((r&0xf8)<<8)|((g&0xfc)<<3)|(b>>3));
}
// One pixel: luma y, chroma u and v (0..255).
inline uint16_t yuv_pixel(int y,int u,int v) {
    int y12=Q12Y*(y-16)+2048,du=u-128,dv=v-128;
    return pack565(clamp8((y12+Q12RV*dv)>>12),clamp8((y12-Q12GU*du-Q12GV*dv)>>12),clamp8((y12+Q12BU*du)>>12));
}
// I420 (w x h, any size; chroma at (x/2, y/2)) to transposed RGB565: t[x*h + y].
inline void yuv420_to_rgb565_t(const uint8_t *y,const uint8_t *u,const uint8_t *v,int ys,int cs,int w,int h,uint16_t *t) {
    for(int row=0;row<h;++row) {
        const uint8_t *yr=y+static_cast<size_t>(row)*ys;
        const uint8_t *ur=u+static_cast<size_t>(row>>1)*cs,*vr=v+static_cast<size_t>(row>>1)*cs;
        uint16_t *out=t+row;
        for(int x=0;x<w;x+=2) {
            int du=ur[x>>1]-128,dv=vr[x>>1]-128;
            int rv=Q12RV*dv+2048,guv=-(Q12GU*du+Q12GV*dv)+2048,bu=Q12BU*du+2048;
            int a=Q12Y*(yr[x]-16);
            out[static_cast<size_t>(x)*h]=pack565(clamp8((a+rv)>>12),clamp8((a+guv)>>12),clamp8((a+bu)>>12));
            if(x+1<w) {
                int b=Q12Y*(yr[x+1]-16);
                out[static_cast<size_t>(x+1)*h]=pack565(clamp8((b+rv)>>12),clamp8((b+guv)>>12),clamp8((b+bu)>>12));
            }
        }
    }
}
// Where a w x h picture lands in the canvas: scaled to fit (aspect kept),
// centered; dw x dh at landscape offset (ox, oy) inside the canvas.
struct Fit {int dw=0,dh=0,ox=0,oy=0;};
inline Fit fit(int w,int h) {
    Fit f;
    if(w<=0 || h<=0)return f;
    if(w>=h) {f.dw=Canvas;f.dh=static_cast<int>((static_cast<long>(h)*Canvas+w/2)/w);}
    else {f.dh=Canvas;f.dw=static_cast<int>((static_cast<long>(w)*Canvas+h/2)/h);}
    if(f.dh<1)f.dh=1;
    if(f.dw<1)f.dw=1;
    f.ox=(Canvas-f.dw)/2;f.oy=(Canvas-f.dh)/2;
    return f;
}
// The transposed picture t (w x h) onto the panel buffer fb (native, PanelW
// a row), the canvas only (native rows CanvasLeft..CanvasLeft+Canvas-1);
// outside the picture: bar. nearest-pixel scaling; a native row that repeats
// the previous one's source column is copied. map: scratch of PanelW entries.
inline void blit_canvas(const uint16_t *t,int w,int h,uint16_t *fb,uint16_t bar,uint16_t *map) {
    Fit f=fit(w,h);
    if(!f.dw || !f.dh)return;
    const int nx0=PanelW-f.oy-f.dh,nx1=PanelW-f.oy;   // the picture's native columns [nx0, nx1)
    for(int nx=nx0;nx<nx1;++nx) {
        int cy=(PanelW-1-f.oy)-nx;                       // landscape row inside the picture
        map[nx]=static_cast<uint16_t>(static_cast<long>(cy)*h/f.dh);
    }
    int prevSx=-1;const uint16_t *prevRow=nullptr;
    for(int cx=0;cx<Canvas;++cx) {
        uint16_t *row=fb+static_cast<size_t>(CanvasLeft+cx)*PanelW;
        int px=cx-f.ox;
        if(px<0 || px>=f.dw) {
            for(int nx=0;nx<PanelW;++nx)row[nx]=bar;
            prevSx=-1;prevRow=nullptr;continue;
        }
        int sx=static_cast<int>(static_cast<long>(px)*w/f.dw);
        if(sx==prevSx && prevRow) {memcpy(row,prevRow,PanelW*sizeof(uint16_t));continue;}
        const uint16_t *col=t+static_cast<size_t>(sx)*h;
        for(int nx=0;nx<nx0;++nx)row[nx]=bar;
        for(int nx=nx0;nx<nx1;++nx)row[nx]=col[map[nx]];
        for(int nx=nx1;nx<PanelW;++nx)row[nx]=bar;
        prevSx=sx;prevRow=row;
    }
}
// The same picture as the panel shows it, for tests: the landscape pixel
// (lx, ly) of the canvas (0..Canvas-1), or bar outside the picture.
inline uint16_t canvas_reference(const uint8_t *y,const uint8_t *u,const uint8_t *v,int ys,int cs,int w,int h,
                                 int lx,int ly,uint16_t bar) {
    Fit f=fit(w,h);
    int px=lx-f.ox,py=ly-f.oy;
    if(px<0 || py<0 || px>=f.dw || py>=f.dh)return bar;
    int sx=static_cast<int>(static_cast<long>(px)*w/f.dw),sy=static_cast<int>(static_cast<long>(py)*h/f.dh);
    return yuv_pixel(y[static_cast<size_t>(sy)*ys+sx],u[static_cast<size_t>(sy>>1)*cs+(sx>>1)],v[static_cast<size_t>(sy>>1)*cs+(sx>>1)]);
}
// A landscape rectangle of the panel buffer darkened toward black by alpha
// (0..255) in native order: x0..x1-1, y0..y1-1 landscape.
inline void darken(uint16_t *fb,int x0,int y0,int x1,int y1,unsigned alpha) {
    if(x0<0)x0=0;
    if(y0<0)y0=0;
    if(x1>PanelH)x1=PanelH;
    if(y1>PanelW)y1=PanelW;
    unsigned keep=255u-alpha;
    for(int lx=x0;lx<x1;++lx) {
        uint16_t *row=fb+static_cast<size_t>(lx)*PanelW;
        for(int nx=PanelW-y1;nx<PanelW-y0;++nx) {
            // blend565(pixel, black, alpha) exactly (GigaAudioUiLogic.h).
            uint16_t p=row[nx];
            unsigned r=(((p>>11)&31u)*keep+127u)/255u,g=(((p>>5)&63u)*keep+127u)/255u,b=((p&31u)*keep+127u)/255u;
            row[nx]=static_cast<uint16_t>((r<<11)|(g<<5)|b);
        }
    }
}
// A landscape strip (width Canvas, rows y0..y0+rows-1) of RGB565 at landscape
// x CanvasLeft, written in native order (16 rows land in one cache line run).
inline void put_strip(uint16_t *fb,const uint16_t *strip,int width,int left,int y0,int rows) {
    for(int x=0;x<width;++x) {
        uint16_t *row=fb+static_cast<size_t>(left+x)*PanelW;
        for(int r=0;r<rows;++r)row[PanelW-1-(y0+r)]=strip[static_cast<size_t>(r)*width+x];
    }
}
}
}
