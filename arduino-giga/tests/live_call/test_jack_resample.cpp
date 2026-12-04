/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The jack's 16 to 48 kHz upsampler (GigaJackResample.h): flat through the
// voice band, the 16 kHz images of the voice filtered out, silence exact.
#include "GigaJackResample.h"
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <vector>
static int failures=0,checks=0;
#define CHECK(c) do {++checks;if(!(c)) {++failures;printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#c);}} while(0)
using mg_giga::jack::Upsampler3;
// Amplitude of frequency f (Hz) in x sampled at fs, by correlation over whole samples.
static double amplitude(const std::vector<int16_t> &x,size_t from,size_t n,double f,double fs) {
    double re=0,im=0;
    for(size_t i=0;i<n;++i) {double ph=2*M_PI*f*(from+i)/fs;re+=x[from+i]*cos(ph);im+=x[from+i]*sin(ph);}
    return 2*sqrt(re*re+im*im)/n;
}
int main() {
    Upsampler3 up;
    // Silence stays exactly silence; a constant stays the same constant.
    {std::vector<int16_t> in(320,0),out(960,1);up.run(in.data(),in.size(),out.data());
     bool zero=true;for(int16_t v:out)if(v)zero=false;CHECK(zero);}
    {up.reset();std::vector<int16_t> in(320,1000),out(960);up.run(in.data(),in.size(),out.data());
     bool flat=true;for(size_t i=200;i<out.size();++i)if(out[i]<999 || out[i]>1001)flat=false;CHECK(flat);}
    // Tones: kept within 0.5 dB to 6 kHz; their images at 16 kHz -/+ f at least 55 dB down
    // (40 dB for 7 kHz, whose 9 kHz image is near the filter's edge).
    struct Case {double f,minImageDb;};
    for(Case c:{Case{300,55},Case{1000,55},Case{3000,55},Case{5000,55},Case{6000,50},Case{7000,40}}) {
        up.reset();
        const size_t N=16000;std::vector<int16_t> in(N),out(3*N);
        for(size_t i=0;i<N;++i)in[i]=static_cast<int16_t>(16000*sin(2*M_PI*c.f*i/16000.0));
        up.run(in.data(),N,out.data());
        size_t from=4800,n=3*N-from-480;   // past the filter's start
        double a=amplitude(out,from,n,c.f,48000),i1=amplitude(out,from,n,16000-c.f,48000),i2=amplitude(out,from,n,16000+c.f,48000);
        double gainDb=20*log10(a/16000),img=20*log10(fmax(i1,i2)/a);
        printf("  %5.0f Hz: gain %+.2f dB, image %.1f dB\n",c.f,gainDb,img);
        if(c.f<=6000)CHECK(fabs(gainDb)<=0.5);
        CHECK(img<=-c.minImageDb);
    }
    // Full scale never wraps (the filter's overshoot clamps).
    {up.reset();std::vector<int16_t> in(1000),out(3000);
     for(size_t i=0;i<in.size();++i)in[i]=(i/8)%2?32767:-32768;
     up.run(in.data(),in.size(),out.data());
     bool ok=true;for(size_t i=1;i<out.size();++i)if((out[i]>20000 && out[i-1]<-20000) && (i%24)>3)ok=false;CHECK(ok);}
    // The gain stage's peak limiter: unity below the ceiling, never above it,
    // and a scaled (not flattened) waveform: at 4x gain a loud tone keeps its shape.
    {using mg_giga::jack::Limiter;Limiter lim;
     bool unity=true;for(int32_t x=-30000;x<=30000;x+=13)if(lim.run(x)!=x)unity=false;
     CHECK(unity && lim.envelope()<=Limiter::Ceiling);
     lim.reset();bool bounded=true;double maxShapeErr=0;int32_t peak=0;
     for(int i=0;i<16000;++i) {
        double s0=sin(2*M_PI*300.0*i/16000.0);
        int32_t x=static_cast<int32_t>(4*20000*s0);   // 4x of -4 dBFS: far past full scale
        int16_t y=lim.run(x);
        if(y>Limiter::Ceiling || y<-Limiter::Ceiling)bounded=false;
        if(abs(y)>peak)peak=abs(y);
        if(i>800) {double g=static_cast<double>(lim.envelope());double ideal=x*(Limiter::Ceiling/g);
                   double err=fabs(y-ideal)/32768.0;if(err>maxShapeErr)maxShapeErr=err;}
     }
     printf("  limiter: peak %d of ceiling %d, shape error %.4f\n",peak,Limiter::Ceiling,maxShapeErr);
     CHECK(bounded && peak>=Limiter::Ceiling-200 && maxShapeErr<0.002);
     CHECK(mg_giga::jack::volume_gain_q12(100)==8192 && mg_giga::jack::volume_gain_q12(50)==4096 &&
           mg_giga::jack::volume_gain_q12(0)==0 && mg_giga::jack::volume_gain_q12(200)==8192);}
    printf("%s jack resample: %d checks, %d failures\n",failures?"FAIL":"PASS",checks,failures);
    return failures?1:0;
}
