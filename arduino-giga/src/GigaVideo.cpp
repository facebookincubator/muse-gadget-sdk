/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma GCC optimize ("O2")
#include "GigaVideo.h"
#include "GigaMemory.h"
#include "GigaVideoBlit.h"
#include "muse_vdec.h"
#include <mbed.h>
#include <atomic>
#include <string.h>
// Every tinyh264 block (TINYH264_CUSTOM_ALLOC, tools/build.sh) comes from the
// SDRAM arena; the two read for every macroblock from the DTCM's hot area
// while it has room. Never the 512 KiB AXI heap (Wi-Fi, TLS, BLE live there).
extern "C" {
void *tinyh264_alloc(size_t n);
void *tinyh264_alloc_hot(size_t n);
void tinyh264_free(void *p);
extern char _edtcm[];   // the linker script's .dtcm end (variants/GIGA/linker_script.ld)
}
namespace {
// The M7's 128 KiB DTCM: zero wait states, no cache, not reachable by DMA.
// The linker places only the relocated vector table there (.dtcm is empty:
// _edtcm sits just past the 664-byte table); this target takes the rest:
//   0x20000400  the transposed RGB565 picture (240 x 240 x 2 = 115,200 B)
//   0x2001C600  tinyh264's hot blocks (6,656 B, a bump area)
//   0x2001E000  this worker's stack (8 KiB)
constexpr uintptr_t TcmBase=0x20000000u,TcmEnd=0x20020000u;
constexpr uintptr_t ScratchAt=0x20000400u,HotAt=0x2001C600u,StackAt=0x2001E000u;
constexpr size_t ScratchBytes=static_cast<size_t>(kGigaVideoMax)*kGigaVideoMax*2u;
constexpr size_t StackBytes=8192u;
static_assert(ScratchAt+ScratchBytes<=HotAt,"the picture and the hot area overlap");
static_assert(StackAt+StackBytes==TcmEnd,"the stack ends the DTCM");
bool tcmUsable() {return reinterpret_cast<uintptr_t>(_edtcm)<=ScratchAt && reinterpret_cast<uintptr_t>(_edtcm)>=TcmBase;}
uint8_t *hotNext=nullptr;size_t hotLive=0;bool tcm=false;
constexpr uint32_t Wake=1;
rtos::Thread *worker=nullptr;
rtos::Mutex hotGuard;
std::atomic<bool> wantStream{false},running{false},keyWanted{false},scratchBusy{false},failed{false};
std::atomic<uint32_t> startGen{0};
GigaVideoParams params;
muse_vstream_t *ring=nullptr;
uint16_t *scratch=nullptr;           // TCM, or SDRAM without it
uint8_t *frame=nullptr;size_t frameCap=0;
GigaVideoPicture published;
rtos::Mutex statsGuard;
GigaVideoStats stats;
template<class F>void withStats(F f) {mbed::ScopedLock<rtos::Mutex> lock(statsGuard);f(stats);}
// More than this waiting in the ring means the decoder fell behind the phone:
// skip to the next keyframe (and ask for one) rather than show old pictures.
// About 2 s of this link (~6.7 KB/s); in steady state the ring holds less
// than one frame, since a frame decodes in ~25 ms.
constexpr uint32_t kBacklogBytes=12u*1024u;
// The picture into the display's slot: converted to RGB565 and published.
void publish(const muse_pic_t &pic,uint16_t number) {
    uint32_t t1=us_ticker_read();
    mg_giga::video::yuv420_to_rgb565_t(pic.y,pic.u,pic.v,pic.y_stride,pic.c_stride,pic.w,pic.h,scratch);
    uint32_t convertUs=us_ticker_read()-t1;
    {
        mbed::ScopedLock<rtos::Mutex> lock(statsGuard);
        published.pixels=scratch;published.w=pic.w;published.h=pic.h;published.number=number;
        published.seq=pic.seq;
        stats.convert_us=convertUs;stats.width=static_cast<uint16_t>(pic.w);stats.height=static_cast<uint16_t>(pic.h);
    }
    scratchBusy.store(true,std::memory_order_release);
}
// Every frame is decoded as it arrives; the display gets the newest picture.
// The decoder never waits for the display: while the display still holds the
// last picture, the newest decoded one is kept (its planes stay valid until
// the next decode) and handed over as soon as the slot frees; one a newer
// decode replaces was never shown (skipped, reported to the phone as dropped).
void run() {
    uint32_t seenGen=0;muse_vdec_t *dec=nullptr;
    bool awaitingKey=true,haveLast=false;uint16_t last=0;
    bool held=false;muse_pic_t heldPic{};uint16_t heldNumber=0;
    auto skipHeld=[&]() {
        if(!held)return;
        held=false;withStats([](GigaVideoStats &s){++s.dropped;++s.s_dropped;++s.s_skipped;});
    };
    for(;;) {
        rtos::ThisThread::flags_wait_any_for(Wake,std::chrono::milliseconds(4));
        uint32_t gen=startGen.load(std::memory_order_acquire);
        bool want=wantStream.load(std::memory_order_acquire);
        if(dec && (!want || gen!=seenGen)) {muse_vdec_close(dec);dec=nullptr;running=false;held=false;}
        if(!want) {awaitingKey=true;haveLast=false;held=false;continue;}
        if(!dec) {
            seenGen=gen;held=false;
            dec=muse_vdec_open(MUSE_VIDEO_CODEC_H264,params.width,params.height);
            if(!dec) {withStats([](GigaVideoStats &s){++s.no_memory;});wantStream=false;failed=true;continue;}
            muse_vdec_limit_refs(dec,4);
            awaitingKey=true;haveLast=false;running=true;
        }
        // The slot freed: the newest picture decoded meanwhile goes now.
        if(held && !scratchBusy.load(std::memory_order_acquire)) {
            held=false;publish(heldPic,heldNumber);
        }
        // Fallen behind (the decoder stalled): drop to the next keyframe.
        if(!awaitingKey && kGigaVideoRing-muse_vstream_available(ring)>kBacklogBytes) {
            awaitingKey=true;keyWanted=true;withStats([](GigaVideoStats &s){++s.s_backlog_skips;});
        }
        for(int burst=0;burst<8 && wantStream.load(std::memory_order_acquire) &&
                         startGen.load(std::memory_order_acquire)==seenGen;++burst) {
            muse_vframe_t f;
            f.len=0;
            int32_t n=muse_vstream_pop(ring,frame,static_cast<uint32_t>(frameCap),&f);
            if(n==0)break;
            bool key=n>0 && (f.flags&MUSE_VIDEO_FRAME_KEY)!=0;
            {
                // f.len is the frame's only when the pop took one (n > 0).
                uint32_t len=n>0?static_cast<uint32_t>(n):0;
                withStats([=](GigaVideoStats &s){
                    ++s.frames;++s.s_frames;if(key)++s.s_keys;
                    if(len>s.s_max_len)s.s_max_len=len;
                    if(n<0)++s.s_damaged;
                    s.resyncs=ring->resyncs;s.ring_overruns=ring->overruns;
                });
            }
            bool gap=n<0 || f.after_gap || (haveLast && !key && f.number!=static_cast<uint16_t>(last+1));
            if(n>0) {haveLast=true;last=f.number;}
            if(gap && !key) awaitingKey=true;
            if(n<0 || (awaitingKey && !key)) {
                bool waiting=n>0;
                withStats([=](GigaVideoStats &s){++s.dropped;++s.s_dropped;if(waiting)++s.s_await;});keyWanted=true;continue;
            }
            skipHeld();   // the next decode may reuse the held picture's planes
            uint32_t t0=us_ticker_read();
            muse_pic_t pic;
            muse_vdec_result_t r=muse_vdec_decode(dec,frame,static_cast<uint32_t>(n),&pic);
            uint32_t decodeUs=us_ticker_read()-t0;
            if(r==MUSE_VDEC_ERROR) {
                awaitingKey=true;keyWanted=true;
                bool oom=muse_vdec_no_memory(dec);
                withStats([oom](GigaVideoStats &s){++s.errors;++s.s_dec_err;++s.s_dropped;if(oom)++s.no_memory;});
                if(oom) {wantStream=false;failed=true;}
                continue;
            }
            if(key)awaitingKey=false;
            if(r!=MUSE_VDEC_PICTURE)continue;
            if(pic.w<=0 || pic.h<=0 || pic.w>kGigaVideoMax || pic.h>kGigaVideoMax) {
                withStats([](GigaVideoStats &s){++s.errors;});continue;
            }
            withStats([=](GigaVideoStats &s){
                ++s.decoded;++s.s_pics;s.s_decode_us_total+=decodeUs;s.decode_us=decodeUs;
                if(decodeUs>s.decode_us_max)s.decode_us_max=decodeUs;
            });
            // A restart under way: never an old stream's picture on the new one.
            if(startGen.load(std::memory_order_acquire)!=seenGen || !wantStream.load(std::memory_order_acquire))break;
            if(scratchBusy.load(std::memory_order_acquire)) {
                held=true;heldPic=pic;heldNumber=f.number;   // the display is busy: keep the newest
                continue;
            }
            publish(pic,f.number);
        }
    }
}
}
extern "C" void *tinyh264_alloc(size_t n) {return giga_alloc(n?n:1);}
extern "C" void *tinyh264_alloc_hot(size_t n) {
    size_t need=(n+7u)&~static_cast<size_t>(7u);
    {
        mbed::ScopedLock<rtos::Mutex> lock(hotGuard);
        if(tcm && hotNext && need && hotNext+need<=reinterpret_cast<uint8_t *>(StackAt)) {
            void *p=hotNext;hotNext+=need;++hotLive;return p;
        }
    }
    return giga_alloc(n?n:1);
}
extern "C" void tinyh264_free(void *p) {
    if(!p)return;
    uintptr_t a=reinterpret_cast<uintptr_t>(p);
    if(a>=HotAt && a<StackAt) {
        mbed::ScopedLock<rtos::Mutex> lock(hotGuard);
        // A bump area: it empties once every hot block went (a stream ends).
        if(hotLive && --hotLive==0)hotNext=reinterpret_cast<uint8_t *>(HotAt);
        return;
    }
    giga_free(p);
}
bool giga_video_begin() {
    if(worker)return true;
    tcm=tcmUsable();
    if(tcm) {
        scratch=reinterpret_cast<uint16_t *>(ScratchAt);hotNext=reinterpret_cast<uint8_t *>(HotAt);
        memset(scratch,0,ScratchBytes);
        // Normal: the main loop (BLE, touch, drawing) runs at Normal too and
        // sleeps every pass; below it the decoder only got those 1 ms naps.
        worker=new rtos::Thread(osPriorityNormal,StackBytes,reinterpret_cast<unsigned char *>(StackAt),"giga-video");
    } else {
        // No free DTCM (a different core's linker script): SDRAM for the
        // picture and the AXI heap for the stack, slower but the same code.
        scratch=static_cast<uint16_t *>(giga_alloc(ScratchBytes));
        if(!scratch)return false;
        worker=new rtos::Thread(osPriorityNormal,StackBytes,nullptr,"giga-video");
    }
    frameCap=kGigaVideoMaxFrame;   // the ring's largest frame (GigaGadget.cpp)
    frame=static_cast<uint8_t *>(giga_alloc(frameCap));
    if(!worker || !frame || worker->start(run)!=osOK) {
        if(frame)giga_free(frame);
        frame=nullptr;delete worker;worker=nullptr;return false;
    }
    withStats([](GigaVideoStats &s){s.tcm=tcm;});
    return true;
}
int giga_video_start(const GigaVideoParams &p,muse_vstream_t *r) {
    if(!worker || !r)return 5;
    if(p.codec!=MUSE_VIDEO_CODEC_H264)return 2;
    if(!p.width || !p.height || p.width>kGigaVideoMax || p.height>kGigaVideoMax)return 3;
    // A decoder for this size: two or three pictures and the macroblock state.
    size_t need=static_cast<size_t>(p.width+32)*(p.height+32)*3u/2u*6u;
    if(!giga_memory_admit(need))return 4;
    params=p;ring=r;keyWanted=false;scratchBusy=false;failed=false;
    withStats([&p](GigaVideoStats &s){
        ++s.streams;s.width=p.width;s.height=p.height;s.decode_us_max=0;
        s.s_frames=s.s_keys=s.s_max_len=s.s_damaged=s.s_await=s.s_dec_err=s.s_pics=0;
        s.s_shown=s.s_dropped=s.s_skipped=s.s_backlog_skips=0;s.s_decode_us_total=0;
    });
    startGen.fetch_add(1,std::memory_order_acq_rel);wantStream.store(true,std::memory_order_release);
    worker->flags_set(Wake);
    return 0;
}
void giga_video_stop() {
    wantStream.store(false,std::memory_order_release);scratchBusy=false;keyWanted=false;
    if(worker)worker->flags_set(Wake);
}
bool giga_video_streaming() {return wantStream.load(std::memory_order_acquire);}
void giga_video_kick() {if(worker && wantStream.load(std::memory_order_relaxed))worker->flags_set(Wake);}
bool giga_video_take(GigaVideoPicture &out) {
    if(!scratchBusy.load(std::memory_order_acquire) || !wantStream.load(std::memory_order_acquire))return false;
    mbed::ScopedLock<rtos::Mutex> lock(statsGuard);
    out=published;return out.pixels!=nullptr;
}
void giga_video_release() {
    scratchBusy.store(false,std::memory_order_release);
    if(worker)worker->flags_set(Wake);
}
void giga_video_note_shown(uint16_t number,uint32_t blitUs,uint32_t presentUs) {
    withStats([=](GigaVideoStats &s){++s.shown;++s.s_shown;s.last_number=number;s.blit_us=blitUs;s.present_us=presentUs;});
}
void giga_video_stats(GigaVideoStats &out) {
    mbed::ScopedLock<rtos::Mutex> lock(statsGuard);
    out=stats;out.streaming=wantStream.load(std::memory_order_acquire);out.tcm=tcm;
}
bool giga_video_take_failure() {return failed.exchange(false,std::memory_order_acq_rel);}
bool giga_video_take_keyframe_request() {
    bool k=keyWanted.exchange(false,std::memory_order_acq_rel);
    if(k)withStats([](GigaVideoStats &s){++s.keyframes_wanted;});
    return k;
}
