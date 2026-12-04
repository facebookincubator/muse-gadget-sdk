/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// The jack's 16 kHz voice to the DAC's 48 kHz: zero-stuffing by three and a
// 96-tap Kaiser-windowed sinc low-pass (cutoff 7.4 kHz, beta 5.65: about
// 60 dB stopband) as a polyphase FIR, 32 taps per output sample. A DAC
// stepping at 16 kHz puts mirror images of the voice at 16 kHz +/- f (a harsh,
// metallic hiss on top of it); at 48 kHz, filtered, they are gone or above
// hearing. Each phase sums to one: unity gain, silence stays exactly zero.
// Plain C++ (float, the M7 has an FPU): host tests check its response.
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
namespace mg_giga {
namespace jack {
// The jack's gain stage after its gain: a peak limiter, not a clipper. The
// gain stays 1 until a sample would pass the ceiling (95 % of full scale);
// then it drops at once so that sample sits at the ceiling, and recovers over
// about 64 ms (1024 samples at 16 kHz). The waveform is only scaled, never
// flattened, so a raised level keeps loud syllables clean.
class Limiter {
public:
    static constexpr int32_t Ceiling=31130;
    void reset() {env_=0;}
    int16_t run(int32_t x) {
        int32_t a=x<0?-x:x;
        env_-=env_>>10;
        if(a>env_)env_=a;
        if(env_<=Ceiling)return static_cast<int16_t>(x);
        int64_t y=static_cast<int64_t>(x)*Ceiling/env_;
        return static_cast<int16_t>(y>Ceiling?Ceiling:y<-Ceiling?-Ceiling:y);
    }
    int32_t envelope() const {return env_;}
private:
    int32_t env_=0;
};
// speaker_volume (0-100) to the jack's gain (Q12): 2x (+6 dB) at 100, unity
// at 50 (the unbuffered output into a headphone is quiet).
inline int32_t volume_gain_q12(uint8_t v) {return static_cast<int32_t>(8192u*(v>100?100u:v)/100u);}
class Upsampler3 {
public:
    static constexpr int L=3,PerPhase=32,Taps=L*PerPhase;
    Upsampler3() {design();reset();}
    void reset() {memset(hist_,0,sizeof(hist_));pos_=0;}
    // n input samples to 3n output samples.
    void run(const int16_t *in,size_t n,int16_t *out) {
        for(size_t i=0;i<n;++i) {
            float x=in?static_cast<float>(in[i]):0.0f;
            // A doubled history: hist_[pos_ .. pos_+PerPhase) is the newest
            // first, contiguous, with no wrap inside the loop.
            pos_=pos_==0?PerPhase-1:pos_-1;
            hist_[pos_]=x;hist_[pos_+PerPhase]=x;
            const float *h=hist_+pos_;
            for(int p=0;p<L;++p) {
                const float *c=coef_[p];float acc=0;
                for(int k=0;k<PerPhase;++k)acc+=c[k]*h[k];
                int32_t v=static_cast<int32_t>(lrintf(acc));
                out[3*i+p]=static_cast<int16_t>(v<-32768?-32768:v>32767?32767:v);
            }
        }
    }
private:
    static double bessel_i0(double x) {
        double sum=1,term=1;
        for(int k=1;k<40;++k) {term*=(x/(2.0*k))*(x/(2.0*k));sum+=term;if(term<1e-12*sum)break;}
        return sum;
    }
    void design() {
        constexpr double Pi=3.14159265358979323846,Cut=7400.0/48000.0,Beta=5.65;
        double h[Taps],mid=(Taps-1)/2.0,i0b=bessel_i0(Beta);
        for(int n=0;n<Taps;++n) {
            double t=n-mid,x=2.0*Cut*t;
            double sinc=fabs(x)<1e-12?1.0:sin(Pi*x)/(Pi*x);
            double r=2.0*n/(Taps-1)-1.0;
            h[n]=2.0*Cut*sinc*bessel_i0(Beta*sqrt(1.0-r*r))/i0b;
        }
        // y[3m+p] = sum_k h[3k+p] x[m-k]; each phase normalized to unity at DC.
        for(int p=0;p<L;++p) {
            double sum=0;
            for(int k=0;k<PerPhase;++k)sum+=h[3*k+p];
            for(int k=0;k<PerPhase;++k)coef_[p][k]=static_cast<float>(h[3*k+p]/sum);
        }
    }
    float coef_[L][PerPhase];
    float hist_[2*PerPhase];
    int pos_=0;
};
}
}
