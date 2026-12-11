/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <math.h>
namespace mg_giga::audio {
constexpr uint32_t Rate=16000,Block=320,MaxMs=20000,MinMs=300;
constexpr size_t PreBlocks=5,PreFrames=Block*PreBlocks;
struct Metrics {
    float level=0,peak=0,bias=0;
    bool biasOk=false,signalOk=false;
    uint32_t rails=0;
};
// The jack is a raw, unipolar A7 ADC input. This removes DC; it cannot
// supply electret bias or act as an analog preamp. No automatic gain boost.
class Pcm16 {
    int64_t dc_=0;
    bool seeded_=false;
    float meter_=0;
public:
    void reset() {dc_=0;seeded_=false;meter_=0;}
    Metrics process(const uint16_t *raw,int16_t *out,size_t n) {return convert(raw,out,n,false);}
    Metrics process_signed(const int16_t *raw,int16_t *out,size_t n) {return convert(raw,out,n,true);}
private:
    template<class T> Metrics convert(const T *raw,int16_t *out,size_t n,bool signedInput) {
        Metrics m;
        if(!raw || !out || !n)return m;
        uint64_t sum=0,squares=0;
        uint32_t peak=0;
        for(size_t i=0;i<n;++i) {
            uint16_t x=signedInput?(uint16_t)((int32_t)raw[i]+32768):(uint16_t)raw[i];sum+=x;
            if(x<=32 || x>=65503)++m.rails;
            int64_t q=(int64_t)x*65536;
            if(!seeded_) {dc_=q;seeded_=true;}
            dc_+=(q-dc_)/256; // 16 ms DC-removal time constant (~10 Hz) at 16 kHz
            int32_t v=(int32_t)((q-dc_)/65536);
            if(v>32767)v=32767;
            if(v< -32768)v= -32768;
            out[i]=(int16_t)v;
            uint32_t mag=v<0?(uint32_t)(-v):(uint32_t)v;
            if(mag>peak)peak=mag;
            squares+=(uint64_t)((int64_t)v*v);
        }
        m.bias=(float)((double)sum/((double)n*65535.0));
        m.biasOk=m.bias>0.0625f && m.bias<0.9375f;
        m.peak=(float)peak/32768.0f;
        float rms=(float)sqrt((double)squares/(double)n)/32768.0f;
        m.signalOk=m.biasOk && rms>=0.0008f && m.rails*4<n;
        float db=20.0f*log10f(rms+0.000001f);
        float value=(db+64.0f)/58.0f;
        if(value<0)value=0;if(value>1)value=1;
        meter_=value>meter_?value:meter_*0.85f+value*0.15f;
        m.level=meter_;return m;
    }
};
inline void wipe(void *p,size_t n) {
    volatile uint8_t *b=static_cast<volatile uint8_t *>(p);
    while(n--)*b++=0;
}
}
