/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// The jack's DMA ring (GigaJack.cpp) without the hardware: positions are
// absolute sample counts; the DMA's read position comes from the caller.
// The DMA's half-transfer and transfer-complete interrupts return the half it
// has just played to silence (dma_half_done), so whatever the DMA reaches past
// the written audio is silence, never last cycle's audio, however late the
// player is. The writer stays within half a ring of the DMA, so that clearing
// never touches audio still to play. Plain C++: host tests drive it with a
// simulated DMA.
#include <stddef.h>
#include <stdint.h>
namespace mg_giga {
namespace jack {
// Positions count DAC samples at 48 kHz (GigaJackResample.h upsamples the 16 kHz voice).
inline constexpr size_t Block=480;                 // 10 ms at 48 kHz
inline constexpr size_t Blocks=16,Words=Block*Blocks,Half=Words/2;   // a 160 ms ring, two halves
inline constexpr size_t Ahead=1920;                // 40 ms written ahead of the read position
inline constexpr size_t Margin=192;                // never closer than 4 ms to the read position
inline constexpr size_t MaxAhead=Half-Margin;      // never further: the half being cleared is the DMA's last
inline constexpr size_t Ramp=960;                  // 20 ms from 0 V to mid-scale, and back
static_assert(Ahead+Margin<=MaxAhead && Ramp+Margin<=MaxAhead,"the ring's margins");
inline constexpr uint32_t word(uint32_t v12) {return v12|(v12<<16);}   // DHR12RD: channel 1 low, channel 2 high
inline constexpr uint32_t Mid=word(2048u);
inline uint32_t sample_word(int16_t s,int32_t gain_q12) {
    int32_t v=2048+((static_cast<int32_t>(s)*gain_q12)>>16);   // 16 to 12 bits, Q12 gain
    if(v<0)v=0;
    if(v>4095)v=4095;
    return word(static_cast<uint32_t>(v));
}
class Ring {
public:
    using Clean=void(*)(const uint32_t *words,size_t count);
    void bind(uint32_t *w,Clean c) {ring_=w;clean_=c;}
    // A stream begins, the DMA at word 0: 0 V rising to mid-scale, then silence.
    void start() {
        silence_=Mid;
        for(size_t i=0;i<Words;++i)ring_[i]=i<Ramp?word(static_cast<uint32_t>(2048u*i/Ramp)):Mid;
        clean(0,Words);
        writer_=Ramp;last_=0;behind_=0;written_=0;
    }
    // The DMA has played half 0 ([0, Half)) or half 1: silence again (an interrupt).
    void dma_half_done(unsigned half) {
        uint32_t v=silence_,*p=ring_+(half&1u)*Half;
        for(size_t i=0;i<Half;++i)p[i]=v;
        if(clean_)clean_(p,Half);
    }
    // reader: the next word the DMA reads, counted from the start.
    size_t room(uint64_t reader) {
        reader=settle(reader);
        uint64_t limit=reader+Ahead;
        return writer_<limit?static_cast<size_t>(limit-writer_):0;
    }
    size_t write(uint64_t reader,const int16_t *pcm,size_t n,int32_t gain_q12) {
        reader=settle(reader);n=capped(reader,n);
        for(size_t i=0;i<n;++i)ring_[(writer_+i)%Words]=sample_word(pcm[i],gain_q12);
        clean(writer_,n);writer_+=n;written_+=n;return n;
    }
    size_t fill(uint64_t reader,size_t n,uint32_t value) {
        reader=settle(reader);n=capped(reader,n);
        for(size_t i=0;i<n;++i)ring_[(writer_+i)%Words]=value;
        clean(writer_,n);writer_+=n;return n;
    }
    // A flush: the audio queued ahead goes (silence from the margin on).
    void flush_ahead(uint64_t reader) {
        reader=settle(reader);
        uint64_t from=reader+Margin;
        if(writer_<=from)return;
        for(uint64_t p=from;p<writer_;++p)ring_[p%Words]=Mid;
        clean(from,static_cast<size_t>(writer_-from));writer_=from;
    }
    // The stop (the stream has ended: what is queued is its silence): from
    // the margin on, mid-scale ramps down to 0 V, then 0 V over everything
    // the DMA has not played, and the halves it plays from now on go to 0 V
    // too (the interrupt and this agree on 0, so the half rule doesn't
    // apply). Returns where it is 0 V.
    uint64_t ramp_down(uint64_t reader) {
        reader=settle(reader);
        silence_=0;
        uint64_t at=reader+Margin,end=reader+Words-Margin,from=at;
        for(size_t i=0;at<end;++i,++at)ring_[at%Words]=i<Ramp?word(static_cast<uint32_t>(2048u*(Ramp-i)/Ramp)):0u;
        clean(from,static_cast<size_t>(end-from));
        writer_=end;return from+Ramp;
    }
    uint64_t writer() const {return writer_;}
    uint32_t behind() const {return behind_;}   // passes that found the writer behind the DMA
    uint64_t written() const {return written_;}
private:
    uint64_t settle(uint64_t reader) {
        if(reader<last_)reader=last_;   // the DMA never goes back
        last_=reader;
        if(writer_<reader+Margin) {
            if(writer_+Block<reader)++behind_;
            writer_=reader+Margin;   // what the DMA reads up to here is silence
        }
        return reader;
    }
    size_t capped(uint64_t reader,size_t n) const {
        uint64_t max=reader+MaxAhead;
        return writer_+n>max?static_cast<size_t>(max>writer_?max-writer_:0):n;
    }
    void clean(uint64_t at,size_t n) {
        if(!n || !clean_)return;
        if(n>Words)n=Words;
        size_t i=static_cast<size_t>(at%Words),first=n<Words-i?n:Words-i;
        clean_(ring_+i,first);
        if(n>first)clean_(ring_,n-first);
    }
    uint32_t *ring_=nullptr;Clean clean_=nullptr;
    volatile uint32_t silence_=Mid;
    uint64_t writer_=0,last_=0,written_=0;
    uint32_t behind_=0;
};
}
}
