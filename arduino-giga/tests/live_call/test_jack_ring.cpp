/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The jack's DMA ring (GigaJackRing.h) against a simulated circular DMA that
// reads one word per sample: what reaches the DAC is the written audio in
// order, then silence, never a replay of last cycle's audio, across stalls,
// flushes, underruns and the stop's ramp.
#include "GigaJackRing.h"
#include <stdio.h>
#include <string.h>
#include <vector>
static int failures=0,checks=0;
#define CHECK(c) do {++checks;if(!(c)) {++failures;printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#c);}} while(0)
using namespace mg_giga::jack;
static uint32_t ringWords[Words];
static size_t cleanedWords=0;
static void cleaned(const uint32_t *p,size_t n) {
    CHECK(p>=ringWords && p+n<=ringWords+Words);cleanedWords+=n;
}
// One word per sample, and the half-transfer / transfer-complete interrupts at each half's end.
struct Dma {
    Ring *r=nullptr;uint64_t pos=0;std::vector<uint32_t> out;
    void run(size_t n) {
        for(size_t i=0;i<n;++i) {
            out.push_back(ringWords[pos%Words]);++pos;
            if(pos%Half==0)r->dma_half_done(static_cast<unsigned>((pos/Half-1)%2));
        }
    }
};
static uint32_t ch1(uint32_t w) {return w&0xfff;}
static uint32_t ch2(uint32_t w) {return (w>>16)&0xfff;}
int main() {
    // Sample mapping: 16 to 12 bits around mid-scale, both channels alike, clamped.
    CHECK(sample_word(0,4096)==Mid);
    CHECK(ch1(sample_word(32767,4096))==4095 && ch1(sample_word(-32768,4096))==0);
    CHECK(ch1(sample_word(16384,4096))==3072 && ch2(sample_word(16384,4096))==3072);
    CHECK(ch1(sample_word(16384,2048))==2560);
    CHECK(ch1(sample_word(32767,8192))==4095 && ch1(sample_word(-32768,8192))==0);   // a boost never wraps
    Ring r;r.bind(ringWords,cleaned);r.start();
    Dma d;d.r=&r;
    CHECK(cleanedWords==Words);
    // Start: 0 V rising to mid-scale over the ramp, then silence.
    d.run(Ramp+16);
    CHECK(ch1(d.out[0])==0 && ch1(d.out[Ramp/2])==1024 && d.out[Ramp]==Mid && d.out[Ramp+15]==Mid);
    for(size_t i=1;i<Ramp;++i)CHECK(ch1(d.out[i])>=ch1(d.out[i-1]));
    // Writing: the DMA then plays exactly the samples written, in order.
    std::vector<int16_t> audio(4000);
    for(size_t i=0;i<audio.size();++i)audio[i]=static_cast<int16_t>((i*97)%20000-10000);
    size_t fed=0,start=d.out.size();
    uint64_t firstAudio=0;
    while(fed<audio.size()) {
        size_t room=r.room(d.pos);
        CHECK(room<=Ahead);
        size_t n=room<audio.size()-fed?room:audio.size()-fed;
        if(n) {if(!fed)firstAudio=r.writer();fed+=r.write(d.pos,audio.data()+fed,n,4096);}
        d.run(Block);   // 10 ms of DMA between passes
    }
    d.run(Words*3);   // the writer stops: the DMA must reach silence, and stay there for whole rings
    size_t at=static_cast<size_t>(firstAudio);
    CHECK(at>=start);
    bool inOrder=true;
    for(size_t i=0;i<audio.size();++i)if(d.out[at+i]!=sample_word(audio[i],4096)) {inOrder=false;break;}
    CHECK(inOrder);
    bool silent=true;
    for(size_t i=at+audio.size();i<d.out.size();++i)if(d.out[i]!=Mid) {silent=false;break;}
    CHECK(silent);   // no stale audio replays after the writer stops
    for(size_t i=start;i<at;++i)CHECK(d.out[i]==Mid);
    // A stall longer than a whole ring: the writer starts again a margin ahead
    // of the DMA, the gap is silence, and it is counted.
    uint32_t behind=r.behind();
    size_t room=r.room(d.pos);CHECK(room>0);
    uint64_t w=r.writer();CHECK(w==d.pos+Margin);
    CHECK(r.behind()==behind+1);
    // Flush: audio queued ahead becomes silence from the margin on.
    size_t n=r.write(d.pos,audio.data(),Ahead-Margin,4096);CHECK(n==Ahead-Margin);
    uint64_t flushAt=d.pos;
    r.flush_ahead(d.pos);CHECK(r.writer()==flushAt+Margin);
    size_t o=d.out.size();d.run(Ahead+Block);
    bool flushed=true;
    for(size_t i=Margin;i<Ahead+Block;++i)if(d.out[o+i]!=Mid) {flushed=false;break;}
    CHECK(flushed);
    // A write stays within half a ring of the DMA: the half an interrupt
    // clears is always one the DMA has played.
    std::vector<int16_t> big(Words*2,1000);
    size_t wrote=r.write(d.pos,big.data(),big.size(),4096);
    CHECK(wrote<=MaxAhead && r.writer()<=d.pos+MaxAhead);
    {
        // Big writes at every phase: nothing written is ever cleared before it plays.
        Ring q;q.bind(ringWords,cleaned);q.start();Dma g;g.r=&q;g.run(Ramp);
        std::vector<int16_t> tone(Words);for(size_t i=0;i<Words;++i)tone[i]=static_cast<int16_t>(1000+(i%7)*100);
        bool intact=true;
        for(int phase=0;phase<40;++phase) {
            uint64_t from=q.room(g.pos)?q.writer():q.writer();
            size_t k=q.write(g.pos,tone.data(),tone.size(),4096);
            size_t o=g.out.size();uint64_t base=g.pos;
            g.run(static_cast<size_t>(from-base)+k+static_cast<size_t>(phase*37%Block));
            for(size_t i=0;i<k;++i)if(g.out[o+static_cast<size_t>(from-base)+i]!=sample_word(tone[i],4096)) {intact=false;break;}
        }
        CHECK(intact);
    }
    // The DMA never goes back: an older reader is taken as the latest.
    uint64_t before=r.writer();CHECK(r.room(d.pos-10)==0 && r.writer()==before);
    // Stop: after what is queued, mid-scale ramps down to 0 V, then 0 V.
    Ring s;s.bind(ringWords,cleaned);s.start();Dma e;e.r=&s;e.run(Ramp);
    for(int i=0;i<4;++i) {size_t k=s.room(e.pos);std::vector<int16_t> z(k,0);s.write(e.pos,z.data(),k,4096);e.run(Block);}
    uint64_t zero=s.ramp_down(e.pos);
    e.run(static_cast<size_t>(zero-e.pos)+Words);
    CHECK(ch1(e.out[static_cast<size_t>(zero)-Ramp])==2048);
    CHECK(e.out[static_cast<size_t>(zero)]==0);
    bool down=true;
    for(size_t i=static_cast<size_t>(zero)-Ramp+1;i<=static_cast<size_t>(zero);++i)if(ch1(e.out[i])>ch1(e.out[i-1]))down=false;
    CHECK(down);
    bool quiet=true;
    for(size_t i=static_cast<size_t>(zero);i<e.out.size();++i)if(e.out[i]!=0)quiet=false;
    CHECK(quiet);   // 0 V once the ramp is over, for good (the cleared halves too)
    printf("%s jack ring: %d checks, %d failures\n",failures?"FAIL":"PASS",checks,failures);
    return failures?1:0;
}
